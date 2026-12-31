// SPDX-License-Identifier: GPL-3.0-only
// Vulkan presentation on the Mac display for drivers without macOS WSI.
// See ReadyVulkanPresent.h for the contract.
#import "ReadyVulkanPresent.h"
#include "ReadyVulkanUploads.h"
#include "ReadyVulkanMemory.h"
#include "ReadyDisplayMode.h"
#include "ReadyTelemetry.h"
#include "ReadyStreamTiming.h"
#include "ReadyGPUFrameClock.h"
#import "ReadyVulkanPresentPyroWave.h"
#include "ReadySpirvFixup.h"
#include "ReadyFrameWait.h"
#include "ReadyDarwinQueue.h"
#include "ReadyAutoPresent.h"
#include "ReadyNativePresentLayers.h"
#include "ReadyPortPresent.h"
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <IOSurface/IOSurface.h>
#include <dlfcn.h>
#import <AppKit/AppKit.h>
#include <pthread.h>
#include <unistd.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <math.h>
#include <errno.h>
#include <string.h>
#include <time.h>
#include <dlfcn.h>
#include <mach/mach.h>

/* Diagnostic: every thread's stack (frame-pointer walk), from inside the
 * process. Mach-O frames are symbolized; others are printed raw. */
__attribute__((visibility("default"))) void ready_vulkan_present_dump_threads(void);
void ready_vulkan_present_dump_threads(void)
{
    thread_act_array_t threads = NULL;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) return;
    const thread_t self = mach_thread_self();
    for (mach_msg_type_number_t t = 0; t < count; ++t) {
        if (threads[t] == self) continue;
        if (thread_suspend(threads[t]) != KERN_SUCCESS) continue;
        arm_thread_state64_t state;
        mach_msg_type_number_t size = ARM_THREAD_STATE64_COUNT;
        if (thread_get_state(threads[t], ARM_THREAD_STATE64, (thread_state_t)&state, &size) == KERN_SUCCESS) {
            uint64_t pc = arm_thread_state64_get_pc(state), lr = arm_thread_state64_get_lr(state);
            uint64_t fp = arm_thread_state64_get_fp(state);
            fprintf(stderr, "READY_THREAD %u pc=0x%llx lr=0x%llx\n", t, (unsigned long long)pc, (unsigned long long)lr);
            uint64_t frames[24] = {pc, lr};
            unsigned n = 2;
            for (; n < 24 && fp && !(fp & 7); ++n) {
                uint64_t next = 0, ret = 0;
                vm_size_t got = 0;
                uint64_t pair[2];
                if (vm_read_overwrite(mach_task_self(), fp, 16, (vm_address_t)pair, &got) != KERN_SUCCESS) break;
                next = pair[0]; ret = pair[1];
                frames[n] = ret & 0x0000ffffffffffffull;
                if (next <= fp) { ++n; break; }
                fp = next;
            }
            for (unsigned i = 0; i < n; ++i) {
                Dl_info info = {0};
                if (frames[i] && dladdr((void *)frames[i], &info) && info.dli_sname)
                    fprintf(stderr, "    0x%llx %s+%lld (%s)\n", (unsigned long long)frames[i], info.dli_sname,
                            (long long)(frames[i] - (uint64_t)info.dli_saddr),
                            info.dli_fname ? strrchr(info.dli_fname, '/') + 1 : "?");
                else if (frames[i])
                    fprintf(stderr, "    0x%llx\n", (unsigned long long)frames[i]);
            }
        }
        thread_resume(threads[t]);
    }
    for (mach_msg_type_number_t t = 0; t < count; ++t) mach_port_deallocate(mach_task_self(), threads[t]);
    vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(*threads));
    mach_port_deallocate(mach_task_self(), self);
}

#define SURFACE_MAGIC UINT64_C(0x5245414459535246)   /* "READYSRF" */
#define SWAPCHAIN_MAGIC UINT64_C(0x5245414459535743) /* "READYSWC" */
#define MAX_IMAGES 8

static struct {
    PFN_vkGetInstanceProcAddr next_instance;
    PFN_vkGetDeviceProcAddr next_device;
} next;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t stat_presented, stat_copy_ns, stat_display_ns;
static _Atomic uint32_t stat_last_pixel;
static _Atomic uint64_t stat_pyrowave_frames, stat_pyrowave_bytes;

/* Keep Granite's unaligned uniform writes off the external card's BAR.
 * A unified device still needs its host-visible memory for staging. */
static PFN_vkGetPhysicalDeviceMemoryProperties pyrowave_next_memory;
static PFN_vkGetPhysicalDeviceMemoryProperties2 pyrowave_next_memory2;
static VKAPI_ATTR void VKAPI_CALL pyrowave_memory(VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties *out)
{
    pyrowave_next_memory(physical, out);
    ready_vulkan_filter_bar(out);
}
static VKAPI_ATTR void VKAPI_CALL pyrowave_memory2(VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties2 *out)
{
    pyrowave_next_memory2(physical, out);
    ready_vulkan_filter_bar(&out->memoryProperties);
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL pyrowave_gipa(VkInstance instance, const char *name)
{
    PFN_vkVoidFunction function = next.next_instance(instance, name);
    if (!name || !function) return function;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)pyrowave_gipa;
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties")) {
        pyrowave_next_memory = (PFN_vkGetPhysicalDeviceMemoryProperties)function;
        return (PFN_vkVoidFunction)pyrowave_memory;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties2") || !strcmp(name, "vkGetPhysicalDeviceMemoryProperties2KHR")) {
        pyrowave_next_memory2 = (PFN_vkGetPhysicalDeviceMemoryProperties2)function;
        return (PFN_vkVoidFunction)pyrowave_memory2;
    }
    return function;
}

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static _Atomic uint32_t display_mode_refresh_mhz;   /* the monitor mode the display path drives, mHz */
static PFN_vkVoidFunction dtrace_next(VkDevice device, const char *name);
static void x18_mode_check(const char *where, atomic_bool *reported);

/* READY_VULKAN_PRESENT=framebuffer copies raw pixels; anything else (the
 * default) uses PyroWave when the device and library allow it. */
static bool want_pyrowave(void)
{
    const char *mode = getenv("READY_VULKAN_PRESENT");
    return !mode || (strcmp(mode, "framebuffer") != 0 && strcmp(mode, "display") != 0);
}
/* READY_VULKAN_PRESENT=display: present on a monitor attached to the GPU
 * itself (VK_KHR_display through the native driver's KMS), not in a Mac
 * window: the application's swapchain is the driver's own, no copy, no
 * encode. */
static bool display_mode(void)
{
    const char *mode = getenv("READY_VULKAN_PRESENT");
    return mode && !strcmp(mode, "display");
}

/* The same monitor when another process owns the card: see ReadyVulkanPresentPort.inc. */
enum { PORT_EXTENSIONS = 8 };
static ReadyPort *port_mode(void);
static uint32_t port_extensions(const VkExtensionProperties *native, uint32_t native_count, const char **names, uint32_t kept);

/* ---------------------------------------------------------------- instances */
typedef struct instance_record {
    VkInstance instance;
    uint32_t upload_api, upload_slot;
    char upload_engine[64];
    PFN_vkDestroyInstance DestroyInstance;
    PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices;
    PFN_vkCreateDevice CreateDevice;
    PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties;
    struct instance_record *next;
} instance_record;
static instance_record *instances;

/* ------------------------------------------------------------------ devices */
typedef struct native_layers_record {
    VkSwapchainKHR swapchain;
    ReadyNativePresentLayers *layers;
    struct native_layers_record *next;
} native_layers_record;

typedef struct device_record {
    native_layers_record *present_layers;
    _Atomic bool has_present_layers;
    dispatch_group_t stream_jobs;  /* drawables and deferred mailbox submits */
    _Atomic(void *) latency_jobs;  /* retained dispatch_group_t, shared by the device's latency queues */
    VkDevice device;
    VkPhysicalDevice physical;
    PFN_vkGetDeviceProcAddr GetDeviceProcAddr;
    PFN_vkDestroyDevice DestroyDevice;
    PFN_vkGetDeviceQueue GetDeviceQueue;
    PFN_vkCreateImage CreateImage;
    PFN_vkDestroyImage DestroyImage;
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
    PFN_vkBindImageMemory BindImageMemory;
    PFN_vkCreateBuffer CreateBuffer;
    PFN_vkDestroyBuffer DestroyBuffer;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
    PFN_vkBindBufferMemory BindBufferMemory;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkMapMemory MapMemory;
    PFN_vkUnmapMemory UnmapMemory;
    PFN_vkCreateCommandPool CreateCommandPool;
    PFN_vkDestroyCommandPool DestroyCommandPool;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
    PFN_vkBeginCommandBuffer BeginCommandBuffer;
    PFN_vkEndCommandBuffer EndCommandBuffer;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
    PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer;
    PFN_vkQueueSubmit QueueSubmit;
    PFN_vkCreateFence CreateFence;
    PFN_vkDestroyFence DestroyFence;
    PFN_vkWaitForFences WaitForFences;
    PFN_vkResetFences ResetFences;
    PFN_vkGetFenceStatus GetFenceStatus;
    PFN_vkDeviceWaitIdle DeviceWaitIdle;
    VkPhysicalDeviceMemoryProperties memory;
    PFN_vkResetCommandBuffer ResetCommandBuffer;
    VkQueue queue;            /* private: copies and acquire signals */
    /* No spare queue: queue is the application's queue 0, so every use of it
     * (the application's included) goes through queue_lock. */
    bool queue_shared;
    /* No spare compute queue either: compute_queue is the application's last
     * queue of that family, used through compute_lock by both (see shared_lock). */
    bool compute_shared;
    bool spirv_fixup;                      /* normalize SPIR-V for this driver (ReadySpirvFixup.h) */
    /* The last monitor swapchain, kept scanning out after the application's
     * swapchain is gone: the next one is created from it (oldSwapchain) and
     * destroys it once it has taken over the screen. */
    VkSwapchainKHR retired_native;
    PFN_vkDestroySwapchainKHR retired_destroy;
    /* What the retired monitor swapchain was made for: a new application swapchain
     * that needs exactly the same one takes it over as it is (no new swapchain, no
     * modeset, no hand-over between two swapchains on the display). */
    VkSurfaceKHR retired_surface;
    VkExtent2D retired_extent;
    VkFormat retired_format;
    VkColorSpaceKHR retired_space;
    VkPresentModeKHR retired_mode;
    uint32_t retired_min_images;
    /* The driver refused a takeover: while the retired monitor swapchain
     * existed, the new one could not present (a display driver whose
     * swapchain owns the display exclusively, e.g. by modeset ownership).
     * From then on a monitor swapchain is destroyed with the application's
     * and the next one starts from a free display. */
    bool takeover_refused;
    PFN_vkQueueSubmit2 QueueSubmit2;
    PFN_vkQueueBindSparse QueueBindSparse;
    PFN_vkQueueWaitIdle QueueWaitIdle;
    VkCommandPool signal_pool;
    VkCommandBuffer signal_commands; /* empty, recorded once */
    uint32_t queue_family;
    uint32_t queue_index;
    /* PyroWave transport: features enabled at creation and PyroWave's view
     * of the device (queue infos and extension names copied). */
    VkInstance instance;
    ReadyPyroWaveFeatures *pyrowave;
    VkDeviceQueueCreateInfo *queue_infos;
    uint32_t queue_info_count;
    char **extensions;
    uint32_t extension_count;
    pthread_mutex_t queue_lock;
    /* Private queues outside the graphics family: PyroWave on async compute
     * (overlaps the game's graphics), framebuffer copies on the DMA engine. */
    VkQueue compute_queue, transfer_queue;
    uint32_t compute_family, compute_index, transfer_family, transfer_index;
    pthread_mutex_t compute_lock, transfer_lock;
    /* VK_AMD_anti_lag (see "AMD Anti-Lag"): the application enabled the driver's extension. */
    bool anti_lag;
    PFN_vkAntiLagUpdateAMD AntiLagUpdateAMD;
    _Atomic bool al_seen;                  /* vkAntiLagUpdateAMD was called */
    struct latency_state *_Atomic al_lat;  /* latency state of the layer swapchain presenting last */
    _Atomic(VkQueue) al_queue;             /* the queue the application presents from */
    struct device_record *next;
} device_record;
static device_record *devices;
static void memstat_start(device_record *d);
static void gputime_start(device_record *d);
static bool async_shared_lock;   /* diagnostic, see encode_queue_mutex */
static bool gputime_enabled(void);
static bool dtrace_enabled(void);
static uint64_t dtrace_tid(void);
static void gputime_encode_begin(VkCommandBuffer cmd, uint32_t image);
static void gputime_encode_end(VkCommandBuffer cmd, uint32_t image);
static void gputime_encode_done(uint32_t image);
static void gputime_frame(void);
static void gp_start(device_record *d);
static void gp_frame(void);
static void gputime_device_gone(device_record *d);
static void stream_publish_display(ReadyTelemetryShared *t, VkExtent2D source, VkExtent2D output, uint32_t refresh_mhz);

static device_record *find_device(VkDevice device)
{
    pthread_mutex_lock(&lock);
    device_record *record = devices;
    while (record && record->device != device) record = record->next;
    pthread_mutex_unlock(&lock);
    return record;
}

/* ----------------------------------------------------------------- surfaces */
typedef struct {
    uint64_t magic;
    CAMetalLayer *layer;          /* retained */
    id<MTLCommandQueue> queue;    /* retained */
    bool monitor;                 /* the pictures go to the shared owner's monitor, the layer stays black */
} ready_surface;

static ready_surface *surface_from(VkSurfaceKHR handle)
{
    ready_surface *surface = (ready_surface *)(uintptr_t)handle;
    return surface && surface->magic == SURFACE_MAGIC ? surface : NULL;
}

typedef struct ready_swapchain {
    uint64_t magic;
    device_record *device;
    ready_surface *surface;
    VkExtent2D extent;
    VkFormat format;
    VkPresentModeKHR mode;
    uint32_t count, next_index;
    VkImage images[MAX_IMAGES];
    VkDeviceMemory image_memory[MAX_IMAGES];
    VkResult framebuffer_error;
    VkBuffer staging[MAX_IMAGES];
    VkDeviceMemory staging_memory[MAX_IMAGES];
    void *mapped[MAX_IMAGES];
    VkCommandBuffer commands[MAX_IMAGES];
    VkFence fences[MAX_IMAGES];
    VkFence probe_fence, probe_fence2;
    VkFence acq_fence[MAX_IMAGES];
    int acquire_mode;
    bool private_present;
    uint32_t last_j;
    VkCommandPool pool;
    ReadyAVClock *av;             /* owned by the counter lease */
    bool traceStream;
    NSData *counterLease;          /* retained independently by pending Metal callbacks */
    id<MTLBuffer> upload;          /* strong, cleared before freeing the C record */
    VkCommandBuffer encode_commands[MAX_IMAGES];
    VkCommandPool encode_pool;
    VkQueue copy_queue, encode_queue;
    pthread_mutex_t *copy_lock, *encode_lock;
    VkExtent2D output;                     /* encoded/displayed size: the window's pixels on its screen */
    ReadyGPUFrameClock *frame_clock;
    ReadyTelemetryShared *counters;         /* Private mapping for this title, including later launches. */
    size_t budget;                         /* PyroWave bytes per frame */
    double refresh_hz;                     /* the window's screen */
    uint32_t mbps, chroma;                 /* Resolved for the coded extent. */
    /* Ready's counters of the stream (ReadyTelemetry): when the game
     * presented each image, and GPU timestamps around its encode. */
    uint64_t present_ns[MAX_IMAGES];
    _Atomic uint32_t published_transport;          /* ReadyStreamTransport last published */
    VkQueryPool stream_queries;            /* 2 per image */
    double timestamp_period;
    bool guarded;                           /* counted in display_guard.users */
    uint64_t timestamp_mask;
    PFN_vkCmdResetQueryPool CmdResetQueryPool;
    PFN_vkCmdWriteTimestamp CmdWriteTimestamp;
    PFN_vkGetQueryPoolResults GetQueryPoolResults;
    PFN_vkDestroyQueryPool DestroyQueryPool;
    ReadyPyroWave *codec;
    _Atomic bool codec_failed;
    /* Asynchronous presentation: one serial worker per swapchain waits for
     * the GPU, decodes and displays, so vkQueuePresentKHR returns at once and
     * the application keeps the GPU fed with the next frame. */
    bool async;
    ReadyPresentationPolicy policy;
    ReadyDarwinQueue flow;
    VkSemaphore mailbox_wait[MAX_IMAGES]; /* external present waits -> worker queue */
    void *worker;                          /* dispatch_queue_t, retained */
    void *codec_free;                      /* dispatch_semaphore_t: the one PyroWave bitstream */
    void *image_free[MAX_IMAGES];          /* dispatch_semaphore_t: worker done with image i */
    _Atomic int sticky_error;              /* a GPU failure seen by the worker */
    /* Display mode with a size the monitor's mode does not have: the game
     * renders into our images, each present blits (scaled) into the
     * driver's KHR_display swapchain and presents that. */
    bool display;
    VkSwapchainKHR native;
    _Atomic uint64_t latency_interval_ns;  /* VK_NV_low_latency2 minimum frame interval, 0 = none */
    void *latency_worker;                  /* retained serial dispatch queue, separate from presentation */
    _Atomic bool latency_mode;             /* the application asked for low latency (Reflex on) */
    struct latency_state *_Atomic lat;     /* see "latency" below; created on first use, never freed */
    VkExtent2D native_extent;
    VkRect2D target;                       /* where the game's image goes on the monitor (aspect kept) */
    VkSurfaceKHR native_surface;           /* the monitor swapchain's parameters (for its reuse) */
    VkColorSpaceKHR native_space;
    VkPresentModeKHR native_mode;
    uint32_t native_min_images;
    PFN_vkCmdClearColorImage CmdClearColorImage;
    uint32_t native_count;
    VkImage native_images[MAX_IMAGES];
    VkSemaphore acquired[MAX_IMAGES], blitted[MAX_IMAGES];
    PFN_vkAcquireNextImageKHR NativeAcquire;
    PFN_vkQueuePresentKHR NativePresent;
    PFN_vkDestroySwapchainKHR NativeDestroy;
    PFN_vkCmdBlitImage CmdBlitImage;
    PFN_vkDestroySemaphore DestroySemaphore;
    /* Monitor color: the copy into the monitor's image goes through a shader
     * that maps sRGB to the panel's primaries (EDID) when gamut is set. */
    bool gamut;
    VkFormat native_format;
    VkSampler sampler;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout pipeline_layout;
    VkDescriptorPool descriptor_pool;
    VkDescriptorSet sets[MAX_IMAGES];
    VkImageView views[MAX_IMAGES], native_views[MAX_IMAGES];
    VkFramebuffer framebuffers[MAX_IMAGES];
    VkRenderPass render_pass;
    VkPipeline pipeline;
    float push[16];
    PFN_vkCmdBeginRenderPass CmdBeginRenderPass;
    PFN_vkCmdEndRenderPass CmdEndRenderPass;
    PFN_vkCmdBindPipeline CmdBindPipeline;
    PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets;
    PFN_vkCmdPushConstants CmdPushConstants;
    PFN_vkCmdDraw CmdDraw;
    /* VK_KHR_present_id / present_wait: the id given with each present, and
     * the highest id whose frame has been shown. */
    uint64_t image_present_id[MAX_IMAGES];
    uint64_t present_done;
    /* Queue (and its lock) of the last present's GPU work: present fences
     * (VK_EXT_swapchain_maintenance1) are signaled after it. */
    VkQueue last_queue;
    pthread_mutex_t *last_lock;
    VkSwapchainKHR retired;   /* previous monitor swapchain, destroyed after two presents */
    uint32_t retired_presents;
    /* Presentation timing for swapchains the layer presents itself
     * (VK_EXT_present_timing, VK_GOOGLE_display_timing, VK_EXT_display_control):
     * see "present timing" below. */
    uint64_t refresh_ns, created_ns, last_shown_ns;
    struct present_timing_entry *timings;  /* queue of VK_EXT_present_timing requests */
    uint32_t timing_capacity, timing_count;
    int32_t image_timing[MAX_IMAGES];      /* entry of the image's pending present, -1 none */
    struct google_timing_entry *google;    /* VK_GOOGLE_display_timing results */
    uint32_t google_count;
    uint32_t image_google_id[MAX_IMAGES];
    uint64_t image_google_desired[MAX_IMAGES];
    bool image_google[MAX_IMAGES];
    /* The present mode of each image's latest present: the swapchain's, or the one the
     * application chose for that present (VkSwapchainPresentModeInfoKHR; vkd3d-proton switches
     * FIFO / IMMEDIATE per present with the game's sync interval). */
    VkPresentModeKHR image_mode[MAX_IMAGES];
    uint64_t acquire_begin[MAX_IMAGES], acquire_end[MAX_IMAGES], acquire_tid[MAX_IMAGES]; /* the image's last acquire */
    /* Presentation by Ready itself (host_surface_present): IOSurfaces the decoded frame is
     * copied into and handed to Ready, which presents them in a layer of its own window. */
    IOSurfaceRef host_surfaces[3];
    void *host_textures[3];                /* id<MTLTexture>, retained */
    uint32_t host_next;
    bool host_off;
    ReadyPortChain *port;                  /* pictures on the shared owner's monitor */
    uint64_t image_latency[MAX_IMAGES];    /* their frames for Reflex, 0 none */
} ready_swapchain;
static VkResult create_port_swapchain(device_record *d, ready_surface *surface, const VkSwapchainCreateInfoKHR *info,
                                      VkSwapchainKHR *output);
static void free_port_swapchain(ready_swapchain *s);
static VkResult acquire_port(ready_swapchain *s, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t *index);

static void gamut_destroy(ready_swapchain *s);

struct present_timing_entry {
    uint64_t present_id, target, times[4];
    VkPresentStageFlagsEXT requested, recorded;
    VkPresentTimingInfoFlagsEXT flags;
    bool complete;
};
struct google_timing_entry { uint32_t id; uint64_t desired, actual, earliest, margin; };
#define GOOGLE_TIMING_KEEP 64u

static ready_swapchain *swapchain_from(VkSwapchainKHR handle)
{
    ready_swapchain *swapchain = (ready_swapchain *)(uintptr_t)handle;
    return swapchain && swapchain->magic == SWAPCHAIN_MAGIC ? swapchain : NULL;
}
/* Reflex on the driver's own swapchain (direct monitor output), see "Reflex on the driver's own swapchain". */
static void direct_reflex_create(device_record *d, VkSwapchainKHR native, uint32_t images);
static void direct_reflex_destroy(VkSwapchainKHR native);
static void driver_frame_forget(VkSwapchainKHR swapchain);
/* Diagnostic windows "<start s>:<seconds>" from the first present (READY_SUBMIT_TRACE, READY_LATENCY_DRIVER_RAW). */
static _Atomic uint64_t diag_base_ns;
static bool diag_window(const char *env, double *from, double *len)
{
    if (*from < 0) {
        const char *e = getenv(env);
        *from = 1e9; *len = 0;
        if (e && sscanf(e, "%lf:%lf", from, len) != 2) *from = 1e9;
    }
    const uint64_t base = atomic_load(&diag_base_ns);
    if (!base || *from >= 1e9) return false;
    struct timespec ts;
    clock_gettime(CLOCK_UPTIME_RAW, &ts);
    const double t = ((double)ts.tv_sec * 1e9 + (double)ts.tv_nsec - (double)base) / 1e9;
    return t >= *from && t < *from + *len;
}
/* ---------------------------------------------------------------- monitor link guard
 * "Connected" is not "showing": the monitor's own registers say whether its receiver for our port
 * is awake and locked on the signal (backend: ready_linux_gpu_display_states_v1; HDMI SCDC,
 * DisplayPort DPCD, DDC/CI). While a monitor swapchain exists this thread follows the output's
 * state: READY_DISPLAY link lines on every change, and when the receiver wakes up after the mode
 * was set (monitor was in standby or on another input) and does not lock by itself, a fresh mode
 * set is requested: the application's next present returns VK_ERROR_OUT_OF_DATE_KHR, it recreates
 * its swapchain, and the monitor's swapchain is then created anew (not reused) so that the driver
 * sets the mode, and trains the link, with the receiver awake. READY_DISPLAY_GUARD=0 disables. */
typedef struct ready_display_state_view {
    uint32_t id;
    int kind, connected, awake, signal, locked, frl, power_mode, input; /* kind 1 HDMI, 2 DisplayPort; -1 = unknown */
    char name[48], detail[200];
} ready_display_state_view; /* = ready_display_state (Engine/Backend/src/ready_display_state.h) */
typedef unsigned (*ready_display_states_fn)(ready_display_state_view *, unsigned, int);
static char display_chosen_name[96]; /* the VK_KHR_display name of the output in use ("... (HDMI-0)") */
static struct {
    atomic_bool running, remodeset, fresh;
    atomic_int users;     /* monitor swapchains alive */
    atomic_int ready;     /* 1 once the receiver reported lock */
    atomic_int kind;      /* of the chosen output, from its name; 0 unknown */
    _Atomic uint64_t presents;
} display_guard;

static void *display_guard_main(void *unused)
{
    (void)unused;
    ready_display_states_fn states_fn = (ready_display_states_fn)dlsym(RTLD_DEFAULT, "ready_linux_gpu_display_states_v1");
    if (!states_fn) { atomic_store(&display_guard.running, false); return NULL; }
    const uint64_t t0 = now_ns();
    uint64_t awake_since = 0, last_request = 0, idle_since = 0, presents_at_request = 0;
    int last = -2, attempts = 0;
    bool said_silent = false;
    for (unsigned n = 0;; ++n) {
        if (!atomic_load(&display_guard.users)) {
            if (!idle_since) idle_since = now_ns();
            if (now_ns() - idle_since > UINT64_C(3000000000)) break; /* no monitor swapchain any more */
        } else idle_since = 0;
        ready_display_state_view states[8];
        const unsigned count = states_fn(states, 8, n % 20 == 0);
        const int kind = atomic_load(&display_guard.kind);
        const ready_display_state_view *o = NULL;
        for (unsigned k = 0; k < count && !o; ++k) if (!kind || states[k].kind == kind) o = &states[k];
        if (!o && count) o = &states[0];
        const uint64_t now = now_ns();
        /* 3 locked, 2 awake, 1 receiver off, 0 no way to know, -1 no output reported */
        const int code = !o ? -1 : o->locked == 1 ? 3 : o->awake == 1 ? 2 : o->awake == 0 ? 1 : 0;
        if (code != last) {
            static const char *const words[] = {"no_output", "unknown (no return channel)", "receiver off (standby or other input)",
                                                "awake, not locked", "link locked"};
            fprintf(stderr, "READY_DISPLAY link %s after=%llu ms%s%s%s%s\n", words[code + 1], (unsigned long long)((now - t0) / 1000000),
                    o ? " output=" : "", o ? o->name : "", o ? " | " : "", o ? o->detail : "");
            last = code;
        }
        if (code == 3) { atomic_store(&display_guard.ready, 1); awake_since = 0; attempts = 0; }
        else if (code == 2) {
            atomic_store(&display_guard.ready, 0);
            if (!awake_since) awake_since = now;
            /* Awake for 3 s with frames going out and still no lock: set the mode again (at most 3 times, 8 s apart). */
            if (now - awake_since > UINT64_C(3000000000) && (!last_request || now - last_request > UINT64_C(8000000000)) &&
                attempts < 3 && atomic_load(&display_guard.presents) > presents_at_request + 10) {
                ++attempts;
                last_request = now;
                presents_at_request = atomic_load(&display_guard.presents);
                atomic_store(&display_guard.remodeset, true);
                fprintf(stderr, "READY_DISPLAY link not locked 3 s after the receiver woke: fresh mode set requested (attempt %d of 3)\n", attempts);
            }
        } else {
            atomic_store(&display_guard.ready, 0);
            awake_since = 0;
            if (code == 1 && !said_silent && now - t0 > UINT64_C(10000000000)) {
                said_silent = true;
                fprintf(stderr, "READY_DISPLAY the monitor does not answer on this output after 10 s of signal: switched off, "
                        "another input selected, or not waking\n");
            }
        }
        usleep(code == 3 && now - t0 > UINT64_C(20000000000) ? 2000000 : 500000);
    }
    atomic_store(&display_guard.running, false);
    return NULL;
}

static void display_guard_start(const char *display_name)
{
    const char *off = getenv("READY_DISPLAY_GUARD");
    if (off && off[0] == '0') return;
    if (display_name) atomic_store(&display_guard.kind, strstr(display_name, "HDMI") ? 1 : strstr(display_name, "DP") ? 2 : 0);
    atomic_fetch_add(&display_guard.users, 1);
    if (!atomic_exchange(&display_guard.running, true)) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, display_guard_main, NULL) == 0) pthread_detach(thread);
        else atomic_store(&display_guard.running, false);
    }
}

static bool subtrace_on(void) { static double from = -1, len; return diag_window("READY_SUBMIT_TRACE", &from, &len); }
static bool subtrace_wanted(void) { return getenv("READY_SUBMIT_TRACE") != NULL; }
static uint64_t subtrace_frame(const void *next);
static void subtrace_gt(uint64_t frame, bool compute, uint32_t slot, uint32_t cbs, uint64_t t0, const char *signals);
static bool strip_submit_ids_wanted(void);
static const void *strip_latency_id(const void *next, bool *stripped);
static int low_latency_setting(void);
/* The mode the layer uses for what the game asked: the settings' mode when one is chosen,
 * else the game's VSync (ReadyAutoPresent.h). Both the Mac and the monitor can tear. */
static VkPresentModeKHR effective_mode(ReadyPresentationPolicy policy, VkPresentModeKHR game)
{
    if (policy.mode) return ready_arm_mode(policy, game);
    return ready_auto_present_mode(READY_MODE_AUTO, game, low_latency_setting(), true);
}
static int anti_lag_setting(void);
static void subtrace_signals1(const VkSubmitInfo *infos, uint32_t count, char *out, size_t size);
static void subtrace_signals2(const VkSubmitInfo2 *infos, uint32_t count, char *out, size_t size);

/* ------------------------------------------------------- present id / wait
 * Applications that pace frames with VK_KHR_present_wait (vkd3d-proton's
 * frame latency, DXVK's, many native games) wait for a present id to be shown.
 * Ready's own swapchains complete an id when its frame reaches the screen
 * (window) or the monitor's swapchain (bridged display, forwarded). */
static pthread_mutex_t present_wait_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t present_wait_cond = PTHREAD_COND_INITIALIZER;

static bool present_trace(void)
{
    static int on = -1;
    if (on < 0) on = getenv("READY_PRESENT_TRACE") != NULL;
    return on;
}

static void present_complete(ready_swapchain *s, uint64_t id)
{
    if (present_trace()) fprintf(stderr, "READY_PTRACE complete swapchain=%p id=%llu\n", (void *)s, (unsigned long long)id);
    if (!id) return;
    pthread_mutex_lock(&present_wait_lock);
    if (id > s->present_done) s->present_done = id;
    pthread_cond_broadcast(&present_wait_cond);
    pthread_mutex_unlock(&present_wait_lock);
}

/* The present id of swapchain n in a VkPresentInfoKHR (VkPresentIdKHR or VkPresentId2KHR), else 0. */
static uint64_t present_id_for(const VkPresentInfoKHR *info, uint32_t n)
{
    for (const VkBaseInStructure *next = info ? info->pNext : NULL; next; next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_PRESENT_ID_KHR) {
            const VkPresentIdKHR *ids = (const VkPresentIdKHR *)next;
            return ids->pPresentIds && n < ids->swapchainCount ? ids->pPresentIds[n] : 0;
        }
        if (next->sType == VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR) {
            const VkPresentId2KHR *ids = (const VkPresentId2KHR *)next;
            return ids->pPresentIds && n < ids->swapchainCount ? ids->pPresentIds[n] : 0;
        }
    }
    return 0;
}

static VkResult present_wait_ours(ready_swapchain *s, uint64_t id, uint64_t timeout)
{
    if (present_trace())
        fprintf(stderr, "READY_PTRACE wait swapchain=%p id=%llu done=%llu timeout=%llu\n", (void *)s, (unsigned long long)id,
                (unsigned long long)s->present_done, (unsigned long long)timeout);
    struct timespec deadline = {0};
    if (timeout != UINT64_MAX) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        const uint64_t ns = (uint64_t)deadline.tv_nsec + timeout % 1000000000;
        deadline.tv_sec += (time_t)(timeout / 1000000000 + ns / 1000000000);
        deadline.tv_nsec = (long)(ns % 1000000000);
    }
    VkResult result = VK_SUCCESS;
    pthread_mutex_lock(&present_wait_lock);
    while (s->present_done < id) {
        const int failed = atomic_load(&s->sticky_error);
        if (failed != VK_SUCCESS) { result = (VkResult)failed; break; }
        if (timeout == 0) { result = VK_TIMEOUT; break; }
        const int status = timeout == UINT64_MAX ? pthread_cond_wait(&present_wait_cond, &present_wait_lock)
                                                 : pthread_cond_timedwait(&present_wait_cond, &present_wait_lock, &deadline);
        if (status == ETIMEDOUT && s->present_done < id) { result = VK_TIMEOUT; break; }
    }
    pthread_mutex_unlock(&present_wait_lock);
    return result;
}

/* ---------------------------------------------------------------- extensions */
static const char *const surface_extensions[] = {
    VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_METAL_SURFACE_EXTENSION_NAME,
    "VK_MVK_macos_surface", VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME,
};
/* Always ours: the driver never sees a Metal layer. */
static bool always_ours(const char *name)
{ return !strcmp(name, VK_EXT_METAL_SURFACE_EXTENSION_NAME) || !strcmp(name, "VK_MVK_macos_surface"); }

static bool listed(const VkExtensionProperties *list, uint32_t count, const char *name)
{
    for (uint32_t i = 0; i < count; ++i) if (!strcmp(list[i].extensionName, name)) return true;
    return false;
}

static VkResult append_extensions(VkResult (*query)(void *, uint32_t *, VkExtensionProperties *), void *context,
                                  const char *const *extra, size_t extra_count, uint32_t *count,
                                  VkExtensionProperties *properties)
{
    uint32_t native = 0;
    VkResult result = query(context, &native, NULL);
    if (result != VK_SUCCESS) return result;
    VkExtensionProperties *list = calloc(native + extra_count, sizeof(*list));
    if (!list) return VK_ERROR_OUT_OF_HOST_MEMORY;
    result = query(context, &native, list);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) { free(list); return result; }
    uint32_t total = native;
    for (size_t i = 0; i < extra_count; ++i) if (!listed(list, total, extra[i])) {
        snprintf(list[total].extensionName, sizeof(list[total].extensionName), "%s", extra[i]);
        list[total++].specVersion = 1;
    }
    if (!properties) { *count = total; free(list); return VK_SUCCESS; }
    uint32_t copy = *count < total ? *count : total;
    memcpy(properties, list, copy * sizeof(*list));
    *count = copy;
    free(list);
    return copy < total ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult query_instance_extensions(void *context, uint32_t *count, VkExtensionProperties *properties)
{
    (void)context;
    PFN_vkEnumerateInstanceExtensionProperties enumerate = (PFN_vkEnumerateInstanceExtensionProperties)
        next.next_instance(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    return enumerate ? enumerate(NULL, count, properties) : VK_ERROR_INITIALIZATION_FAILED;
}

static VKAPI_ATTR VkResult VKAPI_CALL enumerate_instance_extensions(const char *layer, uint32_t *count,
                                                                    VkExtensionProperties *properties)
{
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    return append_extensions(query_instance_extensions, NULL, surface_extensions,
                             sizeof(surface_extensions) / sizeof(surface_extensions[0]), count, properties);
}

static VKAPI_ATTR VkResult VKAPI_CALL create_instance(const VkInstanceCreateInfo *info,
                                                      const VkAllocationCallbacks *allocator, VkInstance *instance)
{
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)next.next_instance(VK_NULL_HANDLE, "vkCreateInstance");
    if (!create || !info) return VK_ERROR_INITIALIZATION_FAILED;
    /* Keep what the driver supports (VK_KHR_surface keeps PRESENT_SRC layouts
     * valid); drop what only this layer provides. */
    uint32_t native_count = 0;
    VkExtensionProperties *native = NULL;
    if (query_instance_extensions(NULL, &native_count, NULL) == VK_SUCCESS &&
        (native = calloc(native_count ? native_count : 1, sizeof(*native))))
        (void)query_instance_extensions(NULL, &native_count, native);
    const char **names = calloc(info->enabledExtensionCount + 3, sizeof(*names));
    if (!names) { free(native); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
        const char *name = info->ppEnabledExtensionNames[i];
        if (always_ours(name) || (native && !listed(native, native_count, name))) continue;
        names[kept++] = name;
    }
    if (display_mode() && native && !port_mode()) {
        static const char *const wanted[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME};
        for (int w = 0; w < 2; ++w) {
            bool present = false;
            for (uint32_t k = 0; k < kept; ++k) if (!strcmp(names[k], wanted[w])) present = true;
            if (!present && listed(native, native_count, wanted[w])) names[kept++] = wanted[w];
        }
    }
    free(native);
    VkInstanceCreateInfo copy = *info;
    copy.enabledExtensionCount = kept;
    copy.ppEnabledExtensionNames = names;
    VkResult result = create(&copy, allocator, instance);
    free(names);
    if (result != VK_SUCCESS) return result;
    instance_record *record = calloc(1, sizeof(*record));
    if (!record) return VK_SUCCESS; /* presentation unavailable for this instance */
    record->instance = *instance;
    if (info->pApplicationInfo) {
        record->upload_api = info->pApplicationInfo->apiVersion;
        if (info->pApplicationInfo->pEngineName)
            strlcpy(record->upload_engine, info->pApplicationInfo->pEngineName, sizeof(record->upload_engine));
    }
    record->upload_slot = ready_upload_open_instance(record->upload_engine, record->upload_api);
    if (!record->upload_slot) record->upload_api = 0;
#define INSTANCE_FN(field, name) record->field = (PFN_##name)next.next_instance(*instance, #name)
    INSTANCE_FN(DestroyInstance, vkDestroyInstance);
    INSTANCE_FN(EnumeratePhysicalDevices, vkEnumeratePhysicalDevices);
    INSTANCE_FN(CreateDevice, vkCreateDevice);
    INSTANCE_FN(EnumerateDeviceExtensionProperties, vkEnumerateDeviceExtensionProperties);
    INSTANCE_FN(GetPhysicalDeviceMemoryProperties, vkGetPhysicalDeviceMemoryProperties);
    INSTANCE_FN(GetPhysicalDeviceQueueFamilyProperties, vkGetPhysicalDeviceQueueFamilyProperties);
#undef INSTANCE_FN
    pthread_mutex_lock(&lock);
    record->next = instances;
    instances = record;
    pthread_mutex_unlock(&lock);
    return VK_SUCCESS;
}

static instance_record *instance_for_physical(VkPhysicalDevice physical)
{
    pthread_mutex_lock(&lock);
    for (instance_record *record = instances; record; record = record->next) {
        VkPhysicalDevice list[16];
        uint32_t count = 16;
        if (record->EnumeratePhysicalDevices(record->instance, &count, list) >= 0)
            for (uint32_t i = 0; i < count; ++i)
                if (list[i] == physical) { pthread_mutex_unlock(&lock); return record; }
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

static VKAPI_ATTR void VKAPI_CALL destroy_instance(VkInstance instance, const VkAllocationCallbacks *allocator)
{
    pthread_mutex_lock(&lock);
    instance_record *record = NULL;
    for (instance_record **link = &instances; *link; link = &(*link)->next)
        if ((*link)->instance == instance) { record = *link; *link = record->next; break; }
    pthread_mutex_unlock(&lock);
    PFN_vkDestroyInstance destroy = record ? record->DestroyInstance :
        (PFN_vkDestroyInstance)next.next_instance(instance, "vkDestroyInstance");
    if (record) ready_upload_close_instance(record->upload_slot);
    free(record);
    if (destroy) destroy(instance, allocator);
}

typedef struct { instance_record *instance; VkPhysicalDevice physical; } device_query;

static VkResult query_device_extensions(void *context, uint32_t *count, VkExtensionProperties *properties)
{
    device_query *query = context;
    return query->instance->EnumerateDeviceExtensionProperties(query->physical, NULL, count, properties);
}

static VKAPI_ATTR VkResult VKAPI_CALL enumerate_device_extensions(VkPhysicalDevice physical, const char *layer,
                                                                  uint32_t *count, VkExtensionProperties *properties)
{
    instance_record *instance = instance_for_physical(physical);
    if (!instance) return VK_ERROR_INITIALIZATION_FAILED;
    if (layer) return instance->EnumerateDeviceExtensionProperties(physical, layer, count, properties);
    static const char *const extra[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    device_query query = {instance, physical};
    return append_extensions(query_device_extensions, &query, extra, 1, count, properties);
}

static PFN_vkVoidFunction present_device_proc(VkDevice device, const char *name);

static VKAPI_ATTR VkResult VKAPI_CALL create_device(VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
                                                    const VkAllocationCallbacks *allocator, VkDevice *device)
{
    instance_record *instance = instance_for_physical(physical);
    if (!instance || !info) return VK_ERROR_INITIALIZATION_FAILED;
    uint32_t native_count = 0;
    VkExtensionProperties *native = NULL;
    device_query query = {instance, physical};
    if (query_device_extensions(&query, &native_count, NULL) == VK_SUCCESS &&
        (native = calloc(native_count ? native_count : 1, sizeof(*native))))
        (void)query_device_extensions(&query, &native_count, native);
    const char **names = calloc(info->enabledExtensionCount + 1 + PORT_EXTENSIONS, sizeof(*names));
    if (!names) { free(native); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    uint32_t kept = 0;
    bool app_anti_lag = false, app_low_latency2 = false;
    for (uint32_t i = 0; names && i < info->enabledExtensionCount; ++i) {
        const char *name = info->ppEnabledExtensionNames[i];
        if (native && !listed(native, native_count, name)) continue;
        if (!strcmp(name, VK_AMD_ANTI_LAG_EXTENSION_NAME)) app_anti_lag = true;
        if (!strcmp(name, VK_NV_LOW_LATENCY_2_EXTENSION_NAME)) app_low_latency2 = true;
        names[kept++] = name;
    }
    kept = port_extensions(native, native_count, names, kept);
    free(native);

    /* One extra queue in the first graphics family: copies and acquire
     * signals never touch the application's (externally synchronized) queues. */
    VkQueueFamilyProperties families[16];
    uint32_t family_count = 16;
    instance->GetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families);
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < family_count && family == UINT32_MAX; ++i)
        if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) family = i;
    VkDeviceQueueCreateInfo *queues = calloc(info->queueCreateInfoCount + 3, sizeof(*queues));
    float *priorities = NULL;
    uint32_t queue_count = info->queueCreateInfoCount, private_index = UINT32_MAX;
    if (queues) memcpy(queues, info->pQueueCreateInfos, queue_count * sizeof(*queues));
    const bool shared_queue = getenv("READY_PRESENT_QUEUE") && !strcmp(getenv("READY_PRESENT_QUEUE"), "shared");
    for (uint32_t i = 0; !shared_queue && queues && family != UINT32_MAX && i < queue_count; ++i) {
        if (queues[i].queueFamilyIndex != family || queues[i].flags) continue;
        if (queues[i].queueCount < families[family].queueCount &&
            (priorities = calloc(queues[i].queueCount + 1, sizeof(float)))) {
            memcpy(priorities, queues[i].pQueuePriorities, queues[i].queueCount * sizeof(float));
            priorities[queues[i].queueCount] = 1.0f;
            private_index = queues[i].queueCount;
            queues[i].pQueuePriorities = priorities;
            queues[i].queueCount += 1;
        }
        family = queues[i].queueCount ? family : family;
        goto queues_ready;
    }
    if (getenv("READY_PRESENT_QUEUE") && !strcmp(getenv("READY_PRESENT_QUEUE"), "shared")) {
        /* Diagnostic: present on queue 0 of the family, no private queue. */
        private_index = UINT32_MAX;
        goto queues_ready;
    }
    if (queues && family != UINT32_MAX) {
        static const float one = 1.0f;
        queues[queue_count++] = (VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family,
            .queueCount = 1, .pQueuePriorities = &one};
        private_index = 0;
    }
queues_ready:;
    /* Async presentation queues: compute-only family (PyroWave encode beside
     * the game's graphics) and transfer-only family (framebuffer copies on the
     * copy engine); each falls back to the private graphics-family queue.
     * READY_PRESENT_ASYNC_QUEUES=0 keeps everything on that one queue. */
    uint32_t compute_family = UINT32_MAX, transfer_family = UINT32_MAX, compute_index = 0, transfer_index = 0;
    float *extra_priorities[2] = {NULL, NULL};
    const char *async_env = getenv("READY_PRESENT_ASYNC_QUEUES");
    const bool async_queues = queues && !shared_queue && !(async_env && !strcmp(async_env, "0"));
    /* Diagnostic, READY_PRESENT_ASYNC_FAMILY=graphics: the encode queue is a
     * second private queue of the graphics family instead of a compute-only one. */
    const char *async_family_env = getenv("READY_PRESENT_ASYNC_FAMILY");
    const bool async_graphics = async_family_env && !strcmp(async_family_env, "graphics");
    {
        const char *lock_env = getenv("READY_PRESENT_ASYNC_LOCK");
        async_shared_lock = lock_env && !strcmp(lock_env, "shared");
    }
    if (async_queues && async_graphics && family != UINT32_MAX && private_index != UINT32_MAX) compute_family = family;
    /* A video or optical-flow family may also say TRANSFER: it is never one of these. */
    const VkQueueFlags engines = VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_VIDEO_ENCODE_BIT_KHR | VK_QUEUE_OPTICAL_FLOW_BIT_NV;
    for (uint32_t f = 0; async_queues && f < family_count; ++f) {
        const VkQueueFlags q = families[f].queueFlags;
        if (q & engines) continue;
        if (compute_family == UINT32_MAX && (q & VK_QUEUE_COMPUTE_BIT) && !(q & VK_QUEUE_GRAPHICS_BIT)) compute_family = f;
        if (transfer_family == UINT32_MAX && (q & VK_QUEUE_TRANSFER_BIT) &&
            !(q & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))) transfer_family = f;
    }
    /* The application may already take every queue of the compute family
     * (vkd3d-proton asks for up to four; RADV has four): the encoder then
     * shares the application's last one, which games rarely use, instead of
     * running on the graphics queue behind the game's frame.
     * READY_PRESENT_ASYNC_SHARE=0 keeps the encoder on the graphics queue. */
    bool compute_shared = false;
    const char *share_env = getenv("READY_PRESENT_ASYNC_SHARE");
    const bool may_share_compute = !(share_env && share_env[0] == '0');
    {
        uint32_t *wanted[2] = {&compute_family, &transfer_family}, *index_of[2] = {&compute_index, &transfer_index};
        for (int k = 0; k < 2; ++k) {
            const uint32_t f = *wanted[k];
            if (f == UINT32_MAX) continue;
            bool placed = false;
            for (uint32_t i = 0; i < queue_count && !placed; ++i) {
                if (queues[i].queueFamilyIndex != f || queues[i].flags) continue;
                placed = true;
                if (k == 0 && may_share_compute && queues[i].queueCount && queues[i].queueCount >= families[f].queueCount) {
                    *index_of[k] = queues[i].queueCount - 1;
                    compute_shared = true;
                    break;
                }
                if (queues[i].queueCount >= families[f].queueCount ||
                    !(extra_priorities[k] = calloc(queues[i].queueCount + 1, sizeof(float)))) { *wanted[k] = UINT32_MAX; break; }
                memcpy(extra_priorities[k], queues[i].pQueuePriorities, queues[i].queueCount * sizeof(float));
                extra_priorities[k][queues[i].queueCount] = 1.0f;
                *index_of[k] = queues[i].queueCount;
                queues[i].pQueuePriorities = extra_priorities[k];
                queues[i].queueCount += 1;
            }
            if (!placed) {
                static const float one = 1.0f;
                queues[queue_count++] = (VkDeviceQueueCreateInfo){
                    .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = f,
                    .queueCount = 1, .pQueuePriorities = &one};
                *index_of[k] = 0;
            }
        }
    }
    VkDeviceCreateInfo copy = *info;
    copy.enabledExtensionCount = kept;
    copy.ppEnabledExtensionNames = names;
    if (queues) { copy.queueCreateInfoCount = queue_count; copy.pQueueCreateInfos = queues; }
    ReadyPyroWaveFeatures *pyrowave = want_pyrowave() && family != UINT32_MAX ?
        ready_pyrowave_prepare_device(&copy, physical, pyrowave_gipa, instance->instance) : NULL;
    VkResult result = ready_upload_create_device(instance->instance, next.next_instance, instance->CreateDevice,
                                                    physical, &copy, allocator, device,
                                                    instance->upload_engine, instance->upload_api);
    ready_pyrowave_restore_device(pyrowave, &copy);
    if (result != VK_SUCCESS && pyrowave) {
        /* Retry exactly as requested, without the encoder's features. */
        ready_pyrowave_release_features(pyrowave);
        pyrowave = NULL;
        result = ready_upload_create_device(instance->instance, next.next_instance, instance->CreateDevice,
                                                    physical, &copy, allocator, device,
                                                    instance->upload_engine, instance->upload_api);
    }
    device_record *record = result == VK_SUCCESS ? calloc(1, sizeof(*record)) : NULL;
    if (record && pyrowave) {
        record->pyrowave = pyrowave;
        record->queue_infos = calloc(copy.queueCreateInfoCount, sizeof(*record->queue_infos));
        record->extensions = calloc(kept + 1, sizeof(char *));
        static const float ones[64] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                                       1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                                       1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
        for (uint32_t i = 0; record->queue_infos && i < copy.queueCreateInfoCount; ++i) {
            record->queue_infos[i] = copy.pQueueCreateInfos[i];
            record->queue_infos[i].pNext = NULL;
            record->queue_infos[i].pQueuePriorities = ones;
        }
        record->queue_info_count = record->queue_infos ? copy.queueCreateInfoCount : 0;
        for (uint32_t i = 0; record->extensions && i < kept; ++i) record->extensions[i] = strdup(names[i]);
        record->extension_count = record->extensions ? kept : 0;
    } else if (pyrowave) {
        ready_pyrowave_release_features(pyrowave);
    }
    free(names);
    free(queues);
    free(priorities);
    free(extra_priorities[0]);
    free(extra_priorities[1]);
    if (result != VK_SUCCESS) return result;
    if (!record) { ready_upload_release_device(*device); return VK_SUCCESS; }
    ready_upload_present_resolver(*device, present_device_proc);
    record->device = *device;
    record->physical = physical;
    record->instance = instance->instance;
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)next.next_instance(instance->instance,
                                                                                "vkGetDeviceProcAddr");
    record->GetDeviceProcAddr = gdpa ? gdpa : next.next_device;
    /* With VK_NV_low_latency2 enabled too the application uses that one (vkd3d-proton never uses
     * both): Reflex above, and the device stays exactly as without Anti-Lag. */
    if (app_anti_lag && !app_low_latency2) {
        record->AntiLagUpdateAMD = (PFN_vkAntiLagUpdateAMD)record->GetDeviceProcAddr(*device, "vkAntiLagUpdateAMD");
        record->anti_lag = record->AntiLagUpdateAMD != NULL;
        fprintf(stderr, "READY_ANTILAG device extension enabled by the application (driver entry %d)\n", record->anti_lag);
    }
    {
        /* SPIR-V normalization: on by default for NVIDIA's proprietary
         * compiler, which needs it; READY_SPIRV_FIXUP=0 turns it off, =1
         * applies it on every driver. */
        const char *fixup = getenv("READY_SPIRV_FIXUP");
        VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
        PFN_vkGetPhysicalDeviceProperties2 get_properties =
            (PFN_vkGetPhysicalDeviceProperties2)next.next_instance(instance->instance, "vkGetPhysicalDeviceProperties2");
        if (get_properties) get_properties(physical, &properties);
        record->spirv_fixup = fixup ? fixup[0] == '1' : driver.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY;
        fprintf(stderr, "READY_PRESENT spirv_fixup=%d driver_id=%d driver=%s %s\n", record->spirv_fixup, (int)driver.driverID,
                driver.driverName, driver.driverInfo);
    }
#define DEVICE_FN(name) record->name = (PFN_vk##name)record->GetDeviceProcAddr(*device, "vk" #name)
    DEVICE_FN(DestroyDevice); DEVICE_FN(GetDeviceQueue); DEVICE_FN(CreateImage); DEVICE_FN(DestroyImage);
    DEVICE_FN(GetImageMemoryRequirements); DEVICE_FN(BindImageMemory); DEVICE_FN(CreateBuffer);
    DEVICE_FN(DestroyBuffer); DEVICE_FN(GetBufferMemoryRequirements); DEVICE_FN(BindBufferMemory);
    DEVICE_FN(AllocateMemory); DEVICE_FN(FreeMemory); DEVICE_FN(MapMemory); DEVICE_FN(UnmapMemory); DEVICE_FN(CreateCommandPool);
    DEVICE_FN(DestroyCommandPool); DEVICE_FN(AllocateCommandBuffers); DEVICE_FN(BeginCommandBuffer);
    DEVICE_FN(EndCommandBuffer); DEVICE_FN(CmdPipelineBarrier); DEVICE_FN(CmdCopyImageToBuffer);
    DEVICE_FN(QueueSubmit); DEVICE_FN(CreateFence); DEVICE_FN(DestroyFence); DEVICE_FN(WaitForFences);
    DEVICE_FN(ResetFences); DEVICE_FN(DeviceWaitIdle); DEVICE_FN(ResetCommandBuffer); DEVICE_FN(GetFenceStatus);
#undef DEVICE_FN
    instance->GetPhysicalDeviceMemoryProperties(physical, &record->memory);
    record->stream_jobs = dispatch_group_create();
    pthread_mutex_init(&record->queue_lock, NULL);
    record->queue_family = family;
    record->queue_index = private_index != UINT32_MAX ? private_index : 0;
    pthread_mutex_init(&record->compute_lock, NULL);
    pthread_mutex_init(&record->transfer_lock, NULL);
    record->compute_family = compute_family;
    record->compute_index = compute_index;
    record->transfer_family = transfer_family;
    record->transfer_index = transfer_index;
    if (compute_family != UINT32_MAX) record->GetDeviceQueue(*device, compute_family, compute_index, &record->compute_queue);
    {
        /* Diagnostic: READY_PRESENT_ASYNC_USE=0 creates the extra queues but leaves them unused. */
        const char *use = getenv("READY_PRESENT_ASYNC_USE");
        if (use && use[0] == '0') record->compute_queue = VK_NULL_HANDLE;
    }
    record->compute_shared = compute_shared && record->compute_queue;
    if (transfer_family != UINT32_MAX) record->GetDeviceQueue(*device, transfer_family, transfer_index, &record->transfer_queue);
    if (private_index != UINT32_MAX) record->GetDeviceQueue(*device, family, private_index, &record->queue);
    else if (family != UINT32_MAX) {
        /* No spare queue in the family: share queue 0. Vulkan requires
         * external synchronization of a queue, and applications submit from
         * threads of their own (vkd3d-proton's queue thread, DXVK's submit
         * thread): their submissions to it are serialized with ours. */
        record->GetDeviceQueue(*device, family, 0, &record->queue);
        record->queue_shared = true;
    }
    record->QueueSubmit2 = (PFN_vkQueueSubmit2)record->GetDeviceProcAddr(*device, "vkQueueSubmit2");
    if (!record->QueueSubmit2) record->QueueSubmit2 = (PFN_vkQueueSubmit2)record->GetDeviceProcAddr(*device, "vkQueueSubmit2KHR");
    record->QueueBindSparse = (PFN_vkQueueBindSparse)record->GetDeviceProcAddr(*device, "vkQueueBindSparse");
    record->QueueWaitIdle = (PFN_vkQueueWaitIdle)record->GetDeviceProcAddr(*device, "vkQueueWaitIdle");
    fprintf(stderr, "READY_PRESENT device=%p private_queue=%p shared=%d family=%u index=%u pyrowave=%d compute=%d:%u%s transfer=%d:%u\n",
            (void *)*device, (void *)record->queue, record->queue_shared, family, private_index, record->pyrowave != NULL,
            (int)compute_family, compute_index, record->compute_shared ? " (shared with the application)" : "",
            (int)transfer_family, transfer_index);
    memstat_start(record);
    gputime_start(record);
    pthread_mutex_lock(&lock);
    record->next = devices;
    devices = record;
    pthread_mutex_unlock(&lock);
    return VK_SUCCESS;
}

/* Set while a direct monitor swapchain presents through Ready's queue. */
static device_record *_Atomic display_direct_device;

static VKAPI_ATTR void VKAPI_CALL destroy_device(VkDevice device, const VkAllocationCallbacks *allocator)
{
    fprintf(stderr, "READY_PRESENT destroy_device %p begin\n", (void *)device);
    pthread_mutex_lock(&lock);
    device_record *record = NULL;
    for (device_record **link = &devices; *link; link = &(*link)->next)
        if ((*link)->device == device) { record = *link; *link = record->next; break; }
    pthread_mutex_unlock(&lock);
    PFN_vkDestroyDevice destroy = record ? record->DestroyDevice :
        (PFN_vkDestroyDevice)next.next_device(device, "vkDestroyDevice");
    if (record) {
        atomic_compare_exchange_strong(&display_direct_device, &(device_record *){record}, NULL);
        dispatch_group_wait(record->stream_jobs, DISPATCH_TIME_FOREVER);
        record->stream_jobs = nil;
        void *jobs = atomic_exchange(&record->latency_jobs, NULL);
        if (jobs) {
            dispatch_group_wait((__bridge dispatch_group_t)jobs, DISPATCH_TIME_FOREVER);
            CFBridgingRelease(jobs);
        }
        gputime_device_gone(record);
        while (record->present_layers) {
            native_layers_record *entry = record->present_layers;
            record->present_layers = entry->next;
            ready_native_present_layers_destroy(entry->layers);
            free(entry);
        }
        if (record->retired_native && record->retired_destroy) record->retired_destroy(device, record->retired_native, NULL);
        if (port_mode()) ready_port_api_v1()->device_gone(port_mode(), device);
        if (record->signal_pool) {
            if (record->DeviceWaitIdle) (void)record->DeviceWaitIdle(device);
            record->DestroyCommandPool(device, record->signal_pool, NULL);
        }
        pthread_mutex_destroy(&record->transfer_lock);
        pthread_mutex_destroy(&record->compute_lock);
        pthread_mutex_destroy(&record->queue_lock);
        ready_pyrowave_release_features(record->pyrowave);
        for (uint32_t i = 0; i < record->extension_count; ++i) free(record->extensions[i]);
        free(record->extensions);
        free(record->queue_infos);
        free(record);
    }
    ready_upload_release_device(device);
    if (destroy) destroy(device, allocator);
}

/* ----------------------------------------------------------------- surfaces */
/* The native driver's function for surfaces and swapchains this layer does
 * not own (display mode). */
static PFN_vkVoidFunction native_instance_fn(const char *name)
{
    pthread_mutex_lock(&lock);
    VkInstance instance = instances ? instances->instance : VK_NULL_HANDLE;
    pthread_mutex_unlock(&lock);
    return instance ? next.next_instance(instance, name) : NULL;
}

/* ------------------------------------------------------------ monitor color */
/* The monitor on the GPU's own output, identified by its EDID (read by the
 * Linux driver in Ready's backend: NVKMS on NVIDIA, DRM sysfs on amdgpu).
 * From it Ready decides, per monitor and per output:
 *  - HDR10: offered to the application only when the EDID declares SMPTE
 *    ST 2084 and the display driver offers an HDR10 surface format;
 *  - gamut: an sRGB image is mapped to the panel's primaries (EDID
 *    chromaticity, white point adapted with Bradford) when the panel differs
 *    from sRGB, the way color-managed desktops do. READY_DISPLAY_GAMUT=off
 *    sends sRGB as is (Windows' default), =force maps even near-sRGB panels. */
#include "ReadyDisplayShaders.h"
typedef struct {
    bool loaded, valid, st2084, hlg, bt2020, map;
    char name[64];
    double xy[4][2]; /* red, green, blue, white */
    double gamma, max_nits, fall_nits, min_nits;
    int driver_hdr;
    float matrix[9]; /* row-major, linear sRGB -> linear panel RGB */
} ready_monitor;
static ready_monitor monitor;

static void mat3_mul(const double a[9], const double b[9], double out[9])
{
    double r[9];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r[i * 3 + j] = a[i * 3] * b[j] + a[i * 3 + 1] * b[3 + j] + a[i * 3 + 2] * b[6 + j];
    memcpy(out, r, sizeof(r));
}
static bool mat3_inv(const double m[9], double out[9])
{
    const double det = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
    if (det > -1e-12 && det < 1e-12) return false;
    const double r[9] = {(m[4] * m[8] - m[5] * m[7]) / det, (m[2] * m[7] - m[1] * m[8]) / det, (m[1] * m[5] - m[2] * m[4]) / det,
                         (m[5] * m[6] - m[3] * m[8]) / det, (m[0] * m[8] - m[2] * m[6]) / det, (m[2] * m[3] - m[0] * m[5]) / det,
                         (m[3] * m[7] - m[4] * m[6]) / det, (m[1] * m[6] - m[0] * m[7]) / det, (m[0] * m[4] - m[1] * m[3]) / det};
    memcpy(out, r, sizeof(r));
    return true;
}
static void xy_to_xyz(const double xy[2], double out[3])
{
    out[0] = xy[0] / xy[1];
    out[1] = 1.0;
    out[2] = (1.0 - xy[0] - xy[1]) / xy[1];
}
/* RGB -> XYZ for primaries + white (rows: X, Y, Z). */
static bool rgb_to_xyz(const double xy[4][2], double out[9])
{
    double r[3], g[3], b[3], w[3];
    xy_to_xyz(xy[0], r); xy_to_xyz(xy[1], g); xy_to_xyz(xy[2], b); xy_to_xyz(xy[3], w);
    const double p[9] = {r[0], g[0], b[0], r[1], g[1], b[1], r[2], g[2], b[2]};
    double inv[9];
    if (!mat3_inv(p, inv)) return false;
    const double sr = inv[0] * w[0] + inv[1] * w[1] + inv[2] * w[2];
    const double sg = inv[3] * w[0] + inv[4] * w[1] + inv[5] * w[2];
    const double sb = inv[6] * w[0] + inv[7] * w[1] + inv[8] * w[2];
    const double m[9] = {p[0] * sr, p[1] * sg, p[2] * sb, p[3] * sr, p[4] * sg, p[5] * sb, p[6] * sr, p[7] * sg, p[8] * sb};
    memcpy(out, m, sizeof(m));
    return true;
}

static void monitor_parse(const uint8_t *e, int size)
{
    static const uint8_t header[8] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
    if (size < 128 || memcmp(e, header, 8)) return;
    const uint8_t lo1 = e[0x19], lo2 = e[0x1A];
    const unsigned raw[8] = {(unsigned)e[0x1B] << 2 | ((lo1 >> 6) & 3), (unsigned)e[0x1C] << 2 | ((lo1 >> 4) & 3),
                             (unsigned)e[0x1D] << 2 | ((lo1 >> 2) & 3), (unsigned)e[0x1E] << 2 | (lo1 & 3),
                             (unsigned)e[0x1F] << 2 | ((lo2 >> 6) & 3), (unsigned)e[0x20] << 2 | ((lo2 >> 4) & 3),
                             (unsigned)e[0x21] << 2 | ((lo2 >> 2) & 3), (unsigned)e[0x22] << 2 | (lo2 & 3)};
    for (int i = 0; i < 4; ++i) {
        monitor.xy[i][0] = raw[i * 2] / 1024.0;
        monitor.xy[i][1] = raw[i * 2 + 1] / 1024.0;
    }
    monitor.gamma = e[0x17] == 0xFF ? 0.0 : (e[0x17] + 100) / 100.0;
    monitor.valid = true;
    for (int i = 0; i < 4; ++i)
        if (monitor.xy[i][1] < 0.01 || monitor.xy[i][0] < 0.01) monitor.valid = false;
    const int extensions = e[0x7E];
    for (int b = 1; b <= extensions && (b + 1) * 128 <= size; ++b) {
        const uint8_t *block = e + b * 128;
        if (block[0] != 0x02) continue; /* CTA-861 */
        const int end = block[2] >= 4 && block[2] <= 127 ? block[2] : 4;
        for (int i = 4; i < end;) {
            const int tag = block[i] >> 5, length = block[i] & 31;
            if (i + length >= 128) break;
            if (tag == 7 && length >= 2) {
                const int extended = block[i + 1];
                if (extended == 6) { /* HDR static metadata */
                    monitor.st2084 = (block[i + 2] & 0x04) != 0;
                    monitor.hlg = (block[i + 2] & 0x08) != 0;
                    if (length >= 4 && block[i + 4]) monitor.max_nits = 50.0 * pow(2.0, block[i + 4] / 32.0);
                    if (length >= 5 && block[i + 5]) monitor.fall_nits = 50.0 * pow(2.0, block[i + 5] / 32.0);
                    if (length >= 6 && monitor.max_nits > 0)
                        monitor.min_nits = monitor.max_nits * pow(block[i + 6] / 255.0, 2.0) / 100.0;
                } else if (extended == 5) { /* colorimetry */
                    monitor.bt2020 = (block[i + 2] & 0x80) != 0;
                }
            }
            i += length + 1;
        }
    }
}

static void monitor_compute_matrix(void)
{
    const char *setting = getenv("READY_DISPLAY_GAMUT");
    const bool off = setting && !strcmp(setting, "off"), force = setting && !strcmp(setting, "force");
    for (int i = 0; i < 9; ++i) monitor.matrix[i] = i % 4 == 0 ? 1.0f : 0.0f;
    if (!monitor.valid || off) return;
    static const double srgb[4][2] = {{0.64, 0.33}, {0.30, 0.60}, {0.15, 0.06}, {0.3127, 0.3290}};
    double from[9], to[9], to_inv[9];
    if (!rgb_to_xyz(srgb, from) || !rgb_to_xyz((const double (*)[2])monitor.xy, to) || !mat3_inv(to, to_inv)) return;
    /* Bradford: sRGB's D65 white -> the panel's white. */
    static const double bradford[9] = {0.8951, 0.2664, -0.1614, -0.7502, 1.7135, 0.0367, 0.0389, -0.0685, 1.0296};
    double bradford_inv[9], ws[3], wd[3];
    (void)mat3_inv(bradford, bradford_inv);
    xy_to_xyz(srgb[3], ws);
    xy_to_xyz(monitor.xy[3], wd);
    double cs[3], cd[3];
    for (int i = 0; i < 3; ++i) {
        cs[i] = bradford[i * 3] * ws[0] + bradford[i * 3 + 1] * ws[1] + bradford[i * 3 + 2] * ws[2];
        cd[i] = bradford[i * 3] * wd[0] + bradford[i * 3 + 1] * wd[1] + bradford[i * 3 + 2] * wd[2];
    }
    const double scale[9] = {cd[0] / cs[0], 0, 0, 0, cd[1] / cs[1], 0, 0, 0, cd[2] / cs[2]};
    double adapt[9], total[9];
    mat3_mul(scale, bradford, adapt);
    mat3_mul(bradford_inv, adapt, adapt);
    mat3_mul(adapt, from, total);
    mat3_mul(to_inv, total, total);
    double deviation = 0;
    for (int i = 0; i < 9; ++i) {
        const double d = fabs(total[i] - (i % 4 == 0 ? 1.0 : 0.0));
        if (d > deviation) deviation = d;
        monitor.matrix[i] = (float)total[i];
    }
    monitor.map = force || deviation > 0.03;
    fprintf(stderr, "READY_DISPLAY gamut deviation=%.3f map=%d matrix=[%.4f %.4f %.4f; %.4f %.4f %.4f; %.4f %.4f %.4f]\n",
            deviation, monitor.map, total[0], total[1], total[2], total[3], total[4], total[5], total[6], total[7], total[8]);
}

typedef int (*ready_display_edid_fn)(unsigned, char *, size_t, uint8_t *, size_t, int *);

static void monitor_load(const char *display_name)
{
    if (monitor.loaded) return;
    monitor.loaded = true;
    monitor.driver_hdr = -1;
    ready_display_edid_fn edid_fn = (ready_display_edid_fn)dlsym(RTLD_DEFAULT, "ready_linux_gpu_display_edid_v1");
    if (!edid_fn) { fprintf(stderr, "READY_DISPLAY no EDID source in this backend\n"); return; }
    static uint8_t edid[2048];
    int chosen = -1, count = 0, size = 0;
    char name[64];
    for (unsigned i = 0; i < 8; ++i) {
        int hdr = -1;
        const int bytes = edid_fn(i, name, sizeof(name), NULL, 0, &hdr);
        if (bytes < 0) break;
        ++count;
        if (chosen < 0 && display_name && name[0] && strstr(display_name, name)) chosen = (int)i;
    }
    if (chosen < 0 && count >= 1) chosen = 0;
    if (chosen < 0) { fprintf(stderr, "READY_DISPLAY no monitor EDID\n"); return; }
    size = edid_fn((unsigned)chosen, monitor.name, sizeof(monitor.name), edid, sizeof(edid), &monitor.driver_hdr);
    if (size > (int)sizeof(edid)) size = (int)sizeof(edid);
    monitor_parse(edid, size);
    char product[14] = {0};
    for (int d = 0x36; size >= 128 && d <= 0x6C; d += 18)
        if (!edid[d] && !edid[d + 1] && edid[d + 3] == 0xFC) {
            memcpy(product, edid + d + 5, 13);
            for (int k = 0; k < 13; ++k) if (product[k] == '\n') product[k] = 0;
        }
    fprintf(stderr, "READY_DISPLAY monitor=\"%s\" connector=%s (display \"%s\", %d of %d) edid=%d valid=%d "
            "red=%.4f,%.4f green=%.4f,%.4f blue=%.4f,%.4f white=%.4f,%.4f gamma=%.2f hdr10=%d hlg=%d bt2020=%d "
            "max_nits=%.0f fall_nits=%.0f min_nits=%.3f driver_hdr=%d\n",
            product, monitor.name, display_name ? display_name : "?", chosen, count, size, monitor.valid,
            monitor.xy[0][0], monitor.xy[0][1], monitor.xy[1][0], monitor.xy[1][1], monitor.xy[2][0], monitor.xy[2][1],
            monitor.xy[3][0], monitor.xy[3][1], monitor.gamma, monitor.st2084, monitor.hlg, monitor.bt2020,
            monitor.max_nits, monitor.fall_nits, monitor.min_nits, monitor.driver_hdr);
    monitor_compute_matrix();
}

/* The monitor follows the game, as a display does under Windows: when the game's
 * window covers its screen and has exactly the size of one of the monitor's modes,
 * the monitor is driven in that mode (the highest refresh it has for it); any other
 * size is scaled to fit the monitor's largest mode, keeping the aspect ratio.
 * READY_DISPLAY_MODE pins one mode. The application keeps the surface of the
 * largest mode; another mode gets its own surface on the same plane. */
static struct {
    VkInstance instance;
    VkDisplayModePropertiesKHR modes[64];
    uint32_t mode_count, default_mode, alt_mode, plane, stack;
    bool pinned;
    VkSurfaceKHR app_surface, alt_surface, active;
    void *window_object;                    /* retained CAMetalLayer or NSView of the game's window */
    PFN_vkCreateDisplayPlaneSurfaceKHR create;
    PFN_vkDestroySurfaceKHR destroy;
} display_state;

/* The game's size (its window, in pixels) and whether that window covers its screen. */
static VkExtent2D display_game_extent(bool *covers_screen)
{
    __block CGSize size = CGSizeZero;
    __block bool covers = true;             /* unknown: assume full screen */
    id object = (__bridge id)display_state.window_object;
    if (!object) { if (covers_screen) *covers_screen = true; return (VkExtent2D){0, 0}; }
    void (^read)(void) = ^{
        CAMetalLayer *layer = [object isKindOfClass:CAMetalLayer.class] ? (CAMetalLayer *)object : nil;
        NSView *view = [object isKindOfClass:NSView.class] ? (NSView *)object : nil;
        if (!view && [layer.delegate isKindOfClass:NSView.class]) view = (NSView *)layer.delegate;
        if (!layer && [view.layer isKindOfClass:CAMetalLayer.class]) layer = (CAMetalLayer *)view.layer;
        if (layer) size = CGSizeMake(layer.bounds.size.width * layer.contentsScale, layer.bounds.size.height * layer.contentsScale);
        else if (view) size = view.bounds.size;
        NSScreen *screen = view.window.screen;
        if (view && screen)
            covers = view.bounds.size.width >= screen.frame.size.width - 1 || view.bounds.size.height >= screen.frame.size.height - 1;
    };
    if (NSThread.isMainThread) read(); else dispatch_sync(dispatch_get_main_queue(), read);
    if (covers_screen) *covers_screen = covers;
    return (VkExtent2D){size.width >= 1 ? (uint32_t)size.width : 0, size.height >= 1 ? (uint32_t)size.height : 0};
}

/* The largest rectangle of the game's aspect ratio inside the monitor's mode, centered. */
static VkRect2D display_fit(VkExtent2D game, VkExtent2D monitor)
{
    if (!game.width || !game.height) return (VkRect2D){{0, 0}, monitor};
    uint64_t width = monitor.width, height = (uint64_t)monitor.width * game.height / game.width;
    if (height > monitor.height) { height = monitor.height; width = (uint64_t)monitor.height * game.width / game.height; }
    if (width + 1 >= monitor.width) width = monitor.width;      /* rounding: no one-pixel borders */
    if (height + 1 >= monitor.height) height = monitor.height;
    return (VkRect2D){{(int32_t)((monitor.width - width) / 2), (int32_t)((monitor.height - height) / 2)},
                      {(uint32_t)width, (uint32_t)height}};
}

static VkResult make_display_surface(VkInstance instance, id window_object, VkSurfaceKHR *output)
{
#define IFN(type, name) type name = (type)next.next_instance(instance, "vk" #name)
    IFN(PFN_vkEnumeratePhysicalDevices, EnumeratePhysicalDevices);
    IFN(PFN_vkGetPhysicalDeviceDisplayPropertiesKHR, GetPhysicalDeviceDisplayPropertiesKHR);
    IFN(PFN_vkGetDisplayModePropertiesKHR, GetDisplayModePropertiesKHR);
    IFN(PFN_vkGetPhysicalDeviceDisplayPlanePropertiesKHR, GetPhysicalDeviceDisplayPlanePropertiesKHR);
    IFN(PFN_vkGetDisplayPlaneSupportedDisplaysKHR, GetDisplayPlaneSupportedDisplaysKHR);
    IFN(PFN_vkCreateDisplayPlaneSurfaceKHR, CreateDisplayPlaneSurfaceKHR);
#undef IFN
    if (!EnumeratePhysicalDevices || !GetPhysicalDeviceDisplayPropertiesKHR || !GetDisplayModePropertiesKHR ||
        !GetPhysicalDeviceDisplayPlanePropertiesKHR || !GetDisplayPlaneSupportedDisplaysKHR ||
        !CreateDisplayPlaneSurfaceKHR) {
        fprintf(stderr, "READY_PRESENT display unavailable: driver lacks VK_KHR_display\n");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkPhysicalDevice physical[4];
    uint32_t physical_count = 4;
    if (EnumeratePhysicalDevices(instance, &physical_count, physical) < 0 || !physical_count)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkPhysicalDevice gpu = physical[0];
    /* Monitors can be slow to wake: wait for one to show up. */
    const char *wait_env = getenv("READY_DISPLAY_WAIT_MS");
    const int wait_ms = wait_env && atoi(wait_env) > 0 ? atoi(wait_env) : 15000;
    VkDisplayPropertiesKHR displays[8];
    uint32_t display_count = 0;
    for (int waited = 0;; waited += 500) {
        display_count = 8;
        if (GetPhysicalDeviceDisplayPropertiesKHR(gpu, &display_count, displays) < 0) display_count = 0;
        if (display_count || waited >= wait_ms) break;
        if (waited % 2000 == 0) fprintf(stderr, "READY_PRESENT display waiting for a monitor (%d ms)\n", waited);
        usleep(500000);
    }
    if (!display_count) { fprintf(stderr, "READY_PRESENT display none connected\n"); return VK_ERROR_INITIALIZATION_FAILED; }
    {
        /* One card with several connected outputs: READY_DISPLAY_CONNECTOR picks the first whose
         * name contains it (e.g. "DP", "HDMI-0"); otherwise the driver's first. */
        const char *want = getenv("READY_DISPLAY_CONNECTOR");
        uint32_t pick = 0;
        for (uint32_t i = 0; want && i < display_count; ++i)
            if (displays[i].displayName && strstr(displays[i].displayName, want)) { pick = i; break; }
        for (uint32_t i = 0; i < display_count; ++i)
            fprintf(stderr, "READY_PRESENT display connected %u: %s%s\n", i, displays[i].displayName ? displays[i].displayName : "?",
                    i == pick ? " (chosen)" : "");
        if (pick) { const VkDisplayPropertiesKHR first = displays[0]; displays[0] = displays[pick]; displays[pick] = first; }
    }
    const VkDisplayKHR display = displays[0].display;
    VkDisplayModePropertiesKHR modes[64];
    uint32_t mode_count = 64;
    if (GetDisplayModePropertiesKHR(gpu, display, &mode_count, modes) < 0 || !mode_count) {
        /* A connector the driver lists without any mode: the monitor's EDID was not read. */
        fprintf(stderr, "READY_PRESENT display %s has no modes (displays=%u): the driver did not detect the monitor\n",
                displays[0].displayName ? displays[0].displayName : "?", display_count);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    {
        /* Every mode the driver offers, in its order (diagnostics: which refresh rates exist). */
        char list[2048];
        size_t used = 0;
        for (uint32_t i = 0; i < mode_count && used + 24 < sizeof(list); ++i)
            used += (size_t)snprintf(list + used, sizeof(list) - used, " %ux%u@%.3f", modes[i].parameters.visibleRegion.width,
                                     modes[i].parameters.visibleRegion.height, modes[i].parameters.refreshRate / 1000.0);
        fprintf(stderr, "%s modes=%u:%s\n", "READY_PRESENT display", mode_count, list);
    }
    const char *mode_env = getenv("READY_DISPLAY_MODE");
    const uint32_t best = ready_display_mode_pick(mode_env, modes, mode_count);
    VkDisplayPlanePropertiesKHR planes[16];
    uint32_t plane_count = 16, plane = UINT32_MAX;
    if (GetPhysicalDeviceDisplayPlanePropertiesKHR(gpu, &plane_count, planes) < 0) plane_count = 0;
    for (uint32_t i = 0; i < plane_count && plane == UINT32_MAX; ++i) {
        VkDisplayKHR supported[8];
        uint32_t supported_count = 8;
        if (GetDisplayPlaneSupportedDisplaysKHR(gpu, i, &supported_count, supported) < 0) continue;
        for (uint32_t k = 0; k < supported_count; ++k) if (supported[k] == display) { plane = i; break; }
    }
    if (plane == UINT32_MAX) { fprintf(stderr, "READY_PRESENT display no plane\n"); return VK_ERROR_INITIALIZATION_FAILED; }
    const VkDisplayModeParametersKHR *chosen = &modes[best].parameters;
    display_mode_refresh_mhz = chosen->refreshRate;
    const VkDisplaySurfaceCreateInfoKHR create = {
        .sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR, .displayMode = modes[best].displayMode,
        .planeIndex = plane, .planeStackIndex = planes[plane].currentStackIndex,
        .transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, .globalAlpha = 1.0f,
        .alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR, .imageExtent = chosen->visibleRegion};
    const VkResult result = CreateDisplayPlaneSurfaceKHR(instance, &create, NULL, output);
    if (result == VK_SUCCESS) {
        if (display_state.window_object) CFBridgingRelease(display_state.window_object);
        memset(&display_state, 0, sizeof(display_state));
        display_state.instance = instance;
        memcpy(display_state.modes, modes, mode_count * sizeof(modes[0]));
        display_state.mode_count = mode_count;
        display_state.default_mode = best;
        display_state.plane = plane;
        display_state.stack = planes[plane].currentStackIndex;
        display_state.pinned = mode_env != NULL;
        display_state.app_surface = display_state.active = *output;
        display_state.window_object = window_object ? (void *)CFBridgingRetain(window_object) : NULL;
        display_state.create = CreateDisplayPlaneSurfaceKHR;
        display_state.destroy = (PFN_vkDestroySurfaceKHR)next.next_instance(instance, "vkDestroySurfaceKHR");
    }
    monitor_load(displays[0].displayName);
    snprintf(display_chosen_name, sizeof(display_chosen_name), "%s", displays[0].displayName ? displays[0].displayName : "");
    fprintf(stderr, "READY_PRESENT display=%s mode=%ux%u@%.3f plane=%u modes=%u result=%d\n",
            displays[0].displayName ? displays[0].displayName : "?", chosen->visibleRegion.width,
            chosen->visibleRegion.height, chosen->refreshRate / 1000.0, plane, mode_count, result);
    return result;
}

static VkResult make_surface(CAMetalLayer *layer, bool on_monitor, VkSurfaceKHR *output)
{
    if (!layer || !output) return VK_ERROR_INITIALIZATION_FAILED;
    ready_surface *surface = calloc(1, sizeof(*surface));
    if (!surface) return VK_ERROR_OUT_OF_HOST_MEMORY;
    surface->magic = SURFACE_MAGIC;
    surface->monitor = on_monitor;
    surface->layer = (__bridge CAMetalLayer *)CFBridgingRetain(layer);
    void (^configure)(void) = ^{
        if (!layer.device) layer.device = MTLCreateSystemDefaultDevice();
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;
    };
    if (NSThread.isMainThread) configure(); else dispatch_sync(dispatch_get_main_queue(), configure);
    surface->queue = (__bridge id<MTLCommandQueue>)CFBridgingRetain([layer.device newCommandQueue]);
    *output = (VkSurfaceKHR)(uintptr_t)surface;
    return VK_SUCCESS;
}

/* Ready hosts the game (READY_WINE_HOSTED, Engine/Wine/patches/0002-ready-hosted-presentation.patch):
 * Ready's window shows the layer of the game's window. On the GPU's own monitor nothing else draws
 * into that layer, so keep it black (twice a second, a clear and a present): Ready then has a
 * frame to show, with its overlay above it and the game's input going through it. */
static void hosted_monitor_placeholder(CAMetalLayer *layer)
{
    static atomic_bool started;
    const char *hosted = getenv("READY_WINE_HOSTED");
    if (!layer || !hosted || strcmp(hosted, "1") || !getenv("READY_HOSTED_GAME_SERVICE")) return;
    if (atomic_exchange(&started, true)) return;  /* Wine keeps one hosted layer per process */
    __weak CAMetalLayer *weak = layer;
    __block id<MTLCommandQueue> commands = nil;
    dispatch_queue_t queue = dispatch_queue_create("app.ready.present.hosted-monitor", DISPATCH_QUEUE_SERIAL);
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
    dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 0), NSEC_PER_SEC / 2, NSEC_PER_SEC / 10);
    dispatch_source_set_event_handler(timer, ^{
        @autoreleasepool {
            CAMetalLayer *current = weak;
            if (!current) { dispatch_source_cancel(timer); return; }
            __block bool ready = false;
            dispatch_sync(dispatch_get_main_queue(), ^{
                CGSize size = CGSizeMake(current.bounds.size.width * current.contentsScale,
                                         current.bounds.size.height * current.contentsScale);
                if (!current.device || size.width < 1 || size.height < 1 || size.width > 8192 || size.height > 8192) return;
                if (!CGSizeEqualToSize(current.drawableSize, size)) current.drawableSize = size;
                ready = true;
            });
            if (!ready) return;
            if (!commands) commands = [current.device newCommandQueue];
            id<CAMetalDrawable> drawable = [current nextDrawable];
            if (!commands || !drawable) return;
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = drawable.texture;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            id<MTLCommandBuffer> buffer = [commands commandBuffer];
            [[buffer renderCommandEncoderWithDescriptor:pass] endEncoding];
            [buffer presentDrawable:drawable];
            [buffer commit];
        }
    });
    dispatch_resume(timer);
    fprintf(stderr, "READY_PRESENT display: Ready hosts the game window; its view stays black\n");
}

static VKAPI_ATTR VkResult VKAPI_CALL create_metal_surface(VkInstance instance, const VkMetalSurfaceCreateInfoEXT *info,
                                                           const VkAllocationCallbacks *allocator, VkSurfaceKHR *surface)
{
    (void)allocator;
    if (display_mode() && info) hosted_monitor_placeholder((CAMetalLayer *)info->pLayer);
    if (display_mode() && !port_mode()) return make_display_surface(instance, info ? (CAMetalLayer *)info->pLayer : nil, surface);
    return info ? make_surface((CAMetalLayer *)info->pLayer, port_mode() != NULL, surface) : VK_ERROR_INITIALIZATION_FAILED;
}

typedef struct { VkStructureType sType; const void *pNext; VkFlags flags; const void *pView; } macos_surface_info;
static VKAPI_ATTR VkResult VKAPI_CALL create_macos_surface(VkInstance instance, const macos_surface_info *info,
                                                           const VkAllocationCallbacks *allocator, VkSurfaceKHR *surface)
{
    (void)allocator;
    if (display_mode() && info && [(__bridge id)info->pView isKindOfClass:CAMetalLayer.class])
        hosted_monitor_placeholder((__bridge CAMetalLayer *)info->pView);
    if (display_mode() && !port_mode()) return make_display_surface(instance, info && info->pView ? (__bridge id)info->pView : nil, surface);
    if (!info || !info->pView) return VK_ERROR_INITIALIZATION_FAILED;
    id object = (__bridge id)info->pView;
    CAMetalLayer *layer = [object isKindOfClass:CAMetalLayer.class] ? object : nil;
    if (!layer && [object isKindOfClass:NSView.class]) {
        NSView *view = object;
        __block CAMetalLayer *made = nil;
        void (^attach)(void) = ^{
            if (![view.layer isKindOfClass:CAMetalLayer.class]) { view.wantsLayer = YES; view.layer = [CAMetalLayer layer]; }
            made = (CAMetalLayer *)view.layer;
        };
        if (NSThread.isMainThread) attach(); else dispatch_sync(dispatch_get_main_queue(), attach);
        layer = made;
    }
    return make_surface(layer, port_mode() != NULL, surface);
}

static VKAPI_ATTR void VKAPI_CALL destroy_surface(VkInstance instance, VkSurfaceKHR handle,
                                                  const VkAllocationCallbacks *allocator)
{
    ready_surface *surface = surface_from(handle);
    if (!surface) {
        PFN_vkDestroySurfaceKHR destroy = (PFN_vkDestroySurfaceKHR)next.next_instance(instance, "vkDestroySurfaceKHR");
        if (handle && handle == display_state.app_surface) {
            if (display_state.alt_surface && destroy) destroy(instance, display_state.alt_surface, NULL);
            if (display_state.window_object) CFBridgingRelease(display_state.window_object);
            memset(&display_state, 0, sizeof(display_state));
        }
        if (destroy && handle) destroy(instance, handle, allocator);
        return;
    }
    surface->magic = 0;
    CFBridgingRelease((__bridge CFTypeRef)surface->queue);
    CFBridgingRelease((__bridge CFTypeRef)surface->layer);
    free(surface);
}

static VKAPI_ATTR VkResult VKAPI_CALL surface_support(VkPhysicalDevice physical, uint32_t family,
                                                      VkSurfaceKHR surface, VkBool32 *supported)
{
    if (!surface_from(surface)) {
        PFN_vkGetPhysicalDeviceSurfaceSupportKHR native =
            (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)native_instance_fn("vkGetPhysicalDeviceSurfaceSupportKHR");
        if (native) return native(physical, family, surface, supported);
    }
    *supported = surface_from(surface) ? VK_TRUE : VK_FALSE;
    return VK_SUCCESS;
}

static VkExtent2D layer_extent(CAMetalLayer *layer)
{
    __block CGSize size = CGSizeZero;
    void (^read)(void) = ^{
        /* The game's size: the layer's bounds at its own scale. drawableSize
         * is ours (the displayed pixels) once a PyroWave swapchain exists. */
        size = CGSizeMake(layer.bounds.size.width * layer.contentsScale, layer.bounds.size.height * layer.contentsScale);
        if (size.width < 1 || size.height < 1) size = layer.drawableSize;
    };
    if (NSThread.isMainThread) read(); else dispatch_sync(dispatch_get_main_queue(), read);
    return (VkExtent2D){(uint32_t)size.width, (uint32_t)size.height};
}

/* A monitor surface is as large as the game's window: the application sizes its
 * swapchain to it and the bridged swapchain brings it to the monitor's mode. */
static void display_capabilities(VkSurfaceKHR handle, VkSurfaceCapabilitiesKHR *capabilities)
{
    if (!handle || handle != display_state.app_surface) return;
    const VkExtent2D game = display_game_extent(NULL);
    if (game.width && game.height) capabilities->currentExtent = game;
    capabilities->minImageExtent = (VkExtent2D){1, 1};
    capabilities->maxImageExtent = (VkExtent2D){16384, 16384};
}

static VKAPI_ATTR VkResult VKAPI_CALL surface_capabilities(VkPhysicalDevice physical, VkSurfaceKHR handle,
                                                           VkSurfaceCapabilitiesKHR *capabilities)
{
    ready_surface *surface = surface_from(handle);
    if (!surface && handle) {
        PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR native = (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)
            native_instance_fn("vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
        if (native) {
            const VkResult result = native(physical, handle, capabilities);
            if (result == VK_SUCCESS) display_capabilities(handle, capabilities);
            return result;
        }
    }
    if (!surface || !capabilities) return VK_ERROR_SURFACE_LOST_KHR;
    VkExtent2D extent = layer_extent(surface->layer);
    *capabilities = (VkSurfaceCapabilitiesKHR){
        .minImageCount = 2, .maxImageCount = MAX_IMAGES,
        .currentExtent = extent.width && extent.height ? extent : (VkExtent2D){UINT32_MAX, UINT32_MAX},
        .minImageExtent = {1, 1}, .maxImageExtent = {16384, 16384}, .maxImageArrayLayers = 1,
        .supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                               VK_IMAGE_USAGE_STORAGE_BIT,
    };
    const ReadyPresentationPolicy policy = ready_presentation_policy();
    if (policy.images) {
        capabilities->minImageCount = policy.images > 2 ? policy.images - 1 : 2;
        capabilities->maxImageCount = policy.images;
    } else if (surface->monitor) capabilities->maxImageCount = READY_SCANOUT_BUFFERS;
    return VK_SUCCESS;
}

/* Every mode, also in low-latency mode: the game must be able to say whether it wants VSync
 * (ReadyAutoPresent.h). Low latency then holds the game at the present wait (FIFO) or at the
 * present's return (the others), see ll_frame. */
static uint32_t available_mode_count(void)
{
    return 3;
}

static VKAPI_ATTR VkResult VKAPI_CALL surface_capabilities2(VkPhysicalDevice physical,
                                                            const VkPhysicalDeviceSurfaceInfo2KHR *info,
                                                            VkSurfaceCapabilities2KHR *capabilities)
{
    if (!surface_from(info->surface)) {
        PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR native = (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)
            native_instance_fn("vkGetPhysicalDeviceSurfaceCapabilities2KHR");
        if (native) {
            const VkResult result = native(physical, info, capabilities);
            if (result == VK_SUCCESS) display_capabilities(info->surface, &capabilities->surfaceCapabilities);
            return result;
        }
    }
    const VkResult result = surface_capabilities(physical, info->surface, &capabilities->surfaceCapabilities);
    for (VkBaseOutStructure *next = (VkBaseOutStructure *)capabilities->pNext; result == VK_SUCCESS && next; next = next->pNext)
        if (next->sType == VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_KHR) {
            /* The layer presents its swapchains itself: any of its modes can follow any other
             * per present (VK_KHR_swapchain_maintenance1). */
            static const VkPresentModeKHR compatible[] = {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR,
                                                          VK_PRESENT_MODE_MAILBOX_KHR};
            const uint32_t count = available_mode_count();
            VkSurfacePresentModeCompatibilityKHR *compat = (VkSurfacePresentModeCompatibilityKHR *)next;
            if (!compat->pPresentModes) compat->presentModeCount = count;
            else {
                const uint32_t n = compat->presentModeCount < count ? compat->presentModeCount : count;
                for (uint32_t m = 0; m < n; ++m) compat->pPresentModes[m] = compatible[m];
                compat->presentModeCount = n;
            }
        } else if (next->sType == VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT) {
            VkPresentTimingSurfaceCapabilitiesEXT *timing = (VkPresentTimingSurfaceCapabilitiesEXT *)next;
            timing->presentTimingSupported = VK_TRUE;
            timing->presentAtAbsoluteTimeSupported = VK_TRUE;
            timing->presentAtRelativeTimeSupported = VK_TRUE;
            timing->presentStageQueries = VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT | VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT |
                                          VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT |
                                          VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT;
        }
    return result;
}

/* Monitor surfaces offer the application the same formats as Ready's window
 * (B8G8R8A8 UNORM and SRGB). NVIDIA's display planes have no B8G8R8A8_SRGB:
 * the application then fell back to UNORM and sent linear values to the
 * monitor (too dark, oversaturated). A format the display lacks is presented
 * through the bridged swapchain, blitted into an sRGB format it has.
 * READY_DISPLAY_FORMATS=native reports the driver's own list. */
static bool display_formats_like_window(void)
{
    const char *mode = getenv("READY_VULKAN_PRESENT");
    const char *formats = getenv("READY_DISPLAY_FORMATS");
    return mode && !strcmp(mode, "display") && !(formats && !strcmp(formats, "native"));
}

static const VkSurfaceFormatKHR formats[] = {
    {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
};

/* Monitor surfaces: Ready's window formats, plus the display driver's HDR10
 * formats when the monitor's EDID declares HDR10 (SMPTE ST 2084). */
static uint32_t display_formats(VkPhysicalDevice physical, VkSurfaceKHR surface, VkSurfaceFormatKHR *out, uint32_t capacity)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < sizeof(formats) / sizeof(formats[0]) && n < capacity; ++i) out[n++] = formats[i];
    const char *hdr_setting = getenv("READY_DISPLAY_HDR");
    const bool hdr_off = hdr_setting && !strcmp(hdr_setting, "off");
    if (hdr_off || !(monitor.st2084 || monitor.driver_hdr == 1)) return n;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR native =
        (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)native_instance_fn("vkGetPhysicalDeviceSurfaceFormatsKHR");
    VkSurfaceFormatKHR have[32];
    uint32_t count = 32;
    if (!native || native(physical, surface, &count, have) < 0) return n;
    for (uint32_t i = 0; i < count && n < capacity; ++i)
        if (have[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) out[n++] = have[i];
    return n;
}

static VKAPI_ATTR VkResult VKAPI_CALL surface_formats(VkPhysicalDevice physical, VkSurfaceKHR surface,
                                                      uint32_t *count, VkSurfaceFormatKHR *list)
{
    if (!surface_from(surface) && display_formats_like_window()) {
        VkSurfaceFormatKHR all[16];
        const uint32_t total = display_formats(physical, surface, all, 16);
        if (!list) { *count = total; return VK_SUCCESS; }
        const uint32_t copy = *count < total ? *count : total;
        memcpy(list, all, copy * sizeof(*list));
        *count = copy;
        return copy < total ? VK_INCOMPLETE : VK_SUCCESS;
    }
    if (!surface_from(surface)) {
        PFN_vkGetPhysicalDeviceSurfaceFormatsKHR native =
            (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)native_instance_fn("vkGetPhysicalDeviceSurfaceFormatsKHR");
        return native ? native(physical, surface, count, list) : VK_ERROR_SURFACE_LOST_KHR;
    }
    const uint32_t total = sizeof(formats) / sizeof(formats[0]);
    if (!list) { *count = total; return VK_SUCCESS; }
    uint32_t copy = *count < total ? *count : total;
    memcpy(list, formats, copy * sizeof(*list));
    *count = copy;
    return copy < total ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL surface_formats2(VkPhysicalDevice physical,
                                                       const VkPhysicalDeviceSurfaceInfo2KHR *info,
                                                       uint32_t *count, VkSurfaceFormat2KHR *list)
{
    if (!surface_from(info->surface) && display_formats_like_window()) {
        VkSurfaceFormatKHR all[16];
        const uint32_t total = display_formats(physical, info->surface, all, 16);
        if (!list) { *count = total; return VK_SUCCESS; }
        const uint32_t copy = *count < total ? *count : total;
        for (uint32_t i = 0; i < copy; ++i) list[i].surfaceFormat = all[i];
        *count = copy;
        return copy < total ? VK_INCOMPLETE : VK_SUCCESS;
    }
    if (!surface_from(info->surface)) {
        PFN_vkGetPhysicalDeviceSurfaceFormats2KHR native =
            (PFN_vkGetPhysicalDeviceSurfaceFormats2KHR)native_instance_fn("vkGetPhysicalDeviceSurfaceFormats2KHR");
        return native ? native(physical, info, count, list) : VK_ERROR_SURFACE_LOST_KHR;
    }
    const uint32_t total = sizeof(formats) / sizeof(formats[0]);
    if (!list) { *count = total; return VK_SUCCESS; }
    uint32_t copy = *count < total ? *count : total;
    for (uint32_t i = 0; i < copy; ++i) list[i].surfaceFormat = formats[i];
    *count = copy;
    return copy < total ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL surface_present_modes(VkPhysicalDevice physical, VkSurfaceKHR surface,
                                                            uint32_t *count, VkPresentModeKHR *modes)
{
    ready_surface *ready = surface_from(surface);
    if (!ready) {
        PFN_vkGetPhysicalDeviceSurfacePresentModesKHR native = (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)
            native_instance_fn("vkGetPhysicalDeviceSurfacePresentModesKHR");
        return native ? native(physical, surface, count, modes) : VK_ERROR_SURFACE_LOST_KHR;
    }
    /* FIFO, IMMEDIATE and MAILBOX also in low-latency mode (READY_LOW_LATENCY): the game's
     * VSync decides the mode (ReadyAutoPresent.h). vkd3d-proton and DXVK pace the game with
     * present ids and vkWaitForPresentKHR only on FIFO swapchains; with VSync off low latency
     * holds the game when its present returns instead (ll_frame). */
    static const VkPresentModeKHR available[] = {
        VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR};
    const uint32_t total = available_mode_count();
    if (!modes) { *count = total; return VK_SUCCESS; }
    uint32_t copy = *count < total ? *count : total;
    memcpy(modes, available, copy * sizeof(*modes));
    *count = copy;
    return copy < total ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL present_rectangles(VkPhysicalDevice physical, VkSurfaceKHR handle,
                                                         uint32_t *count, VkRect2D *rects)
{
    ready_surface *surface = surface_from(handle);
    if (!surface) {
        PFN_vkGetPhysicalDevicePresentRectanglesKHR native = (PFN_vkGetPhysicalDevicePresentRectanglesKHR)
            native_instance_fn("vkGetPhysicalDevicePresentRectanglesKHR");
        return native ? native(physical, handle, count, rects) : VK_ERROR_SURFACE_LOST_KHR;
    }
    if (!rects) { *count = 1; return VK_SUCCESS; }
    if (*count < 1) return VK_INCOMPLETE;
    rects[0] = (VkRect2D){{0, 0}, layer_extent(surface->layer)};
    *count = 1;
    return VK_SUCCESS;
}

/* --------------------------------------------------------------- swapchains */
static uint32_t memory_type(const device_record *device, uint32_t bits, VkMemoryPropertyFlags wanted,
                            VkMemoryPropertyFlags preferred)
{
    for (int pass = 0; pass < 2; ++pass)
        for (uint32_t i = 0; i < device->memory.memoryTypeCount; ++i) {
            VkMemoryPropertyFlags flags = device->memory.memoryTypes[i].propertyFlags;
            VkMemoryPropertyFlags need = pass == 0 ? wanted | preferred : wanted;
            if ((bits & (1u << i)) && (flags & need) == need) return i;
        }
    return UINT32_MAX;
}

/* Latency requests must be ordered per swapchain without serializing them
 * with the presentation worker that supplies the GPU completion timestamps. */
static void drain_latency_calls(ready_swapchain *s)
{
    if (!s->latency_worker) return;
    dispatch_queue_t queue = CFBridgingRelease(s->latency_worker);
    s->latency_worker = NULL;
    dispatch_sync(queue, ^{});
}

static void free_swapchain(ready_swapchain *swapchain)
{
    if (swapchain) drain_latency_calls(swapchain);
    if (swapchain && swapchain->port) { free_port_swapchain(swapchain); return; }
    if (swapchain && swapchain->guarded) { swapchain->guarded = false; atomic_fetch_sub(&display_guard.users, 1); }
    device_record *d = swapchain->device;
    if (swapchain->worker) {
        dispatch_sync((__bridge dispatch_queue_t)swapchain->worker, ^{});
        CFBridgingRelease(swapchain->worker);
        swapchain->worker = NULL;
    }
    /* The worker also writes timing records for superseded presents. */
    free(swapchain->timings);
    free(swapchain->google);
    if (swapchain->flow.permits) {
        fprintf(stderr, "READY_PRESENT policy-summary arm accepted=%llu replaced=%llu peak=%u flight=%u\n",
                (unsigned long long)swapchain->flow.accepted, (unsigned long long)swapchain->flow.replaced,
                swapchain->flow.peak, swapchain->flow.depth);
        CFBridgingRelease(swapchain->flow.permits);
    }
    if (swapchain->codec_free) CFBridgingRelease(swapchain->codec_free);
    for (uint32_t i = 0; i < MAX_IMAGES; ++i)
        if (swapchain->image_free[i]) CFBridgingRelease(swapchain->image_free[i]);
    for (uint32_t k = 0; k < 3; ++k) {
        if (swapchain->host_textures[k]) CFRelease(swapchain->host_textures[k]);
        if (swapchain->host_surfaces[k]) CFRelease(swapchain->host_surfaces[k]);
        swapchain->host_textures[k] = NULL;
        swapchain->host_surfaces[k] = NULL;
    }
    if (swapchain->display) fprintf(stderr, "READY_PRESENT display_teardown wait_idle begin\n");
    /* Other swapchains on this device can have deferred mailbox work. */
    pthread_mutex_lock(&d->queue_lock);
    pthread_mutex_lock(&d->compute_lock);
    pthread_mutex_lock(&d->transfer_lock);
    if (d->DeviceWaitIdle) (void)d->DeviceWaitIdle(d->device);
    pthread_mutex_unlock(&d->transfer_lock);
    pthread_mutex_unlock(&d->compute_lock);
    pthread_mutex_unlock(&d->queue_lock);
    if (swapchain->display) {
        fprintf(stderr, "READY_PRESENT display_teardown wait_idle done; retiring monitor swapchain\n");
        if (swapchain->retired && swapchain->NativeDestroy) swapchain->NativeDestroy(d->device, swapchain->retired, NULL);
        if (d->retired_native && d->retired_destroy) d->retired_destroy(d->device, d->retired_native, NULL);
        d->retired_native = VK_NULL_HANDLE;
        if (d->takeover_refused) {
            if (swapchain->native && swapchain->NativeDestroy) swapchain->NativeDestroy(d->device, swapchain->native, NULL);
            fprintf(stderr, "READY_PRESENT display_teardown monitor swapchain destroyed (driver refuses takeover)\n");
        } else {
            d->retired_native = swapchain->native;
            d->retired_destroy = swapchain->NativeDestroy;
            d->retired_surface = swapchain->native_surface;
            d->retired_extent = swapchain->native_extent;
            d->retired_format = swapchain->native_format;
            d->retired_space = swapchain->native_space;
            d->retired_mode = swapchain->native_mode;
            d->retired_min_images = swapchain->native_min_images;
            fprintf(stderr, "READY_PRESENT display_teardown monitor swapchain retired (still scanning out)\n");
        }
        gamut_destroy(swapchain);
        for (uint32_t i = 0; i < MAX_IMAGES && swapchain->DestroySemaphore; ++i) {
            if (swapchain->acquired[i]) swapchain->DestroySemaphore(d->device, swapchain->acquired[i], NULL);
            if (swapchain->blitted[i]) swapchain->DestroySemaphore(d->device, swapchain->blitted[i], NULL);
        }
    }
    for (uint32_t i = 0; i < MAX_IMAGES; ++i) {
        if (swapchain->mailbox_wait[i]) swapchain->DestroySemaphore(d->device, swapchain->mailbox_wait[i], NULL);
        if (swapchain->fences[i]) d->DestroyFence(d->device, swapchain->fences[i], NULL);
        if (swapchain->acq_fence[i]) d->DestroyFence(d->device, swapchain->acq_fence[i], NULL);
        if (swapchain->staging[i]) d->DestroyBuffer(d->device, swapchain->staging[i], NULL);
        if (swapchain->staging_memory[i]) d->FreeMemory(d->device, swapchain->staging_memory[i], NULL);
        if (swapchain->images[i]) d->DestroyImage(d->device, swapchain->images[i], NULL);
        if (swapchain->image_memory[i]) d->FreeMemory(d->device, swapchain->image_memory[i], NULL);
    }
    if (swapchain->probe_fence) d->DestroyFence(d->device, swapchain->probe_fence, NULL);
    if (swapchain->probe_fence2) d->DestroyFence(d->device, swapchain->probe_fence2, NULL);
    ready_pyrowave_destroy(swapchain->codec);
    if (swapchain->stream_queries && swapchain->DestroyQueryPool)
        swapchain->DestroyQueryPool(d->device, swapchain->stream_queries, NULL);
    if (swapchain->pool) d->DestroyCommandPool(d->device, swapchain->pool, NULL);
    if (swapchain->encode_pool) d->DestroyCommandPool(d->device, swapchain->encode_pool, NULL);
    ready_gpu_frame_destroy(swapchain->frame_clock);
    swapchain->upload = nil;
    if (swapchain->counterLease) swapchain->counterLease = nil;
    else ready_telemetry_writer_close(swapchain->counters);
    swapchain->magic = 0;
    free(swapchain);
}

static VkResult record_copy(ready_swapchain *s, uint32_t i)
{
    device_record *d = s->device;
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkResult result = d->BeginCommandBuffer(s->commands[i], &begin);
    if (result != VK_SUCCESS) return result;
    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT, .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = s->images[i], .subresourceRange = range};
    d->CmdPipelineBarrier(s->commands[i], VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &barrier);
    const VkBufferImageCopy region = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {s->extent.width, s->extent.height, 1}};
    d->CmdCopyImageToBuffer(s->commands[i], s->images[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            s->staging[i], 1, &region);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    const VkBufferMemoryBarrier host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .buffer = s->staging[i], .size = VK_WHOLE_SIZE};
    d->CmdPipelineBarrier(s->commands[i], VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                          0, 0, NULL, 1, &host, 1, &barrier);
    return d->EndCommandBuffer(s->commands[i]);
}

static VkResult create_stream_commands(ready_swapchain *s, uint32_t family, VkCommandPool *pool,
                                       VkCommandBuffer *commands)
{
    device_record *d = s->device;
    const VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VkCommandPool created;
    VkResult result = d->CreateCommandPool(d->device, &pool_info, NULL, &created);
    if (result != VK_SUCCESS) return result;
    *pool = created;
    const VkCommandBufferAllocateInfo command_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = *pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = s->count};
    return d->AllocateCommandBuffers(d->device, &command_info, commands);
}

/* A stream normally never copies an uncompressed framebuffer. Allocate
 * the readbacks and upload only for that transport, including the first
 * fallback after a recording or decoder failure. The swapchain owns
 * partial allocations too, so teardown handles every failure path. */
static VkResult create_framebuffer_copy(ready_swapchain *s)
{
    device_record *d = s->device;
    const VkDeviceSize bytes = (VkDeviceSize)s->extent.width * s->extent.height * 4;
    const uint32_t family = d->transfer_queue ? d->transfer_family : d->queue_family;
    VkResult result = create_stream_commands(s, family, &s->pool, s->commands);
    if (result != VK_SUCCESS) return result;
    const VkBufferCreateInfo buffer = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    for (uint32_t i = 0; i < s->count; ++i) {
        VkBuffer staging;
        result = d->CreateBuffer(d->device, &buffer, NULL, &staging);
        if (result != VK_SUCCESS) return result;
        s->staging[i] = staging;
        VkMemoryRequirements requirements;
        d->GetBufferMemoryRequirements(d->device, s->staging[i], &requirements);
        const uint32_t type = memory_type(d, requirements.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                          VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (type == UINT32_MAX) return VK_ERROR_OUT_OF_HOST_MEMORY;
        const VkMemoryAllocateInfo allocate = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size, .memoryTypeIndex = type};
        VkDeviceMemory memory;
        result = d->AllocateMemory(d->device, &allocate, NULL, &memory);
        if (result != VK_SUCCESS) return result;
        s->staging_memory[i] = memory;
        result = d->BindBufferMemory(d->device, s->staging[i], s->staging_memory[i], 0);
        if (result != VK_SUCCESS) return result;
        result = d->MapMemory(d->device, s->staging_memory[i], 0, VK_WHOLE_SIZE, 0, &s->mapped[i]);
        if (result != VK_SUCCESS) return result;
        result = record_copy(s, i);
        if (result != VK_SUCCESS) return result;
    }
    id<MTLBuffer> upload = [s->surface->layer.device newBufferWithLength:(NSUInteger)bytes
                                                                options:MTLResourceStorageModeShared];
    if (!upload) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->upload = upload;
    return VK_SUCCESS;
}

static VkResult ensure_framebuffer_copy(ready_swapchain *s)
{
    pthread_mutex_lock(s->copy_lock);
    if (!s->upload && s->framebuffer_error == VK_SUCCESS)
        s->framebuffer_error = create_framebuffer_copy(s);
    VkResult result = s->framebuffer_error;
    pthread_mutex_unlock(s->copy_lock);
    return result;
}

/* PyroWave (Granite) takes this lock only around its own queue submissions. */
static _Atomic uint64_t pyrowave_queue_locks;
static void queue_lock(void *context)
{
    atomic_fetch_add(&pyrowave_queue_locks, 1);
    pthread_mutex_lock(&((device_record *)context)->queue_lock);
}
static void queue_unlock(void *context) { pthread_mutex_unlock(&((device_record *)context)->queue_lock); }
/* Diagnostic, READY_PRESENT_ASYNC_LOCK=shared: the encode queue is locked
 * with the private queue's lock, so the layer never submits to both at once. */
static pthread_mutex_t *encode_queue_mutex(device_record *d)
{
    return d->compute_queue && (d->compute_shared || !async_shared_lock) ? &d->compute_lock : &d->queue_lock;
}
static void compute_queue_lock(void *context)
{
    atomic_fetch_add(&pyrowave_queue_locks, 1);
    pthread_mutex_lock(encode_queue_mutex(context));
}
static void compute_queue_unlock(void *context) { pthread_mutex_unlock(encode_queue_mutex(context)); }
/* The codec may submit to the private queue and to the encode queue: its
 * lock covers both (always in this order; the layer itself never holds one
 * while taking the other). */
static void codec_queues_lock(void *context)
{
    device_record *d = context;
    atomic_fetch_add(&pyrowave_queue_locks, 1);
    pthread_mutex_lock(&d->queue_lock);
    if (encode_queue_mutex(d) != &d->queue_lock) pthread_mutex_lock(&d->compute_lock);
}
static void codec_queues_unlock(void *context)
{
    device_record *d = context;
    if (encode_queue_mutex(d) != &d->queue_lock) pthread_mutex_unlock(&d->compute_lock);
    pthread_mutex_unlock(&d->queue_lock);
}

/* The window's size in pixels on the screen showing it, and that screen's
 * refresh rate (main thread). Falls back to the main screen. */
static void displayed_size(CAMetalLayer *layer, VkExtent2D fallback, VkExtent2D *size, double *refresh)
{
    __block CGFloat scale = 0;
    __block CGSize points = CGSizeZero;
    __block NSInteger hz = 0;
    void (^read)(void) = ^{
        NSScreen *screen = nil;
        for (NSWindow *window in NSApp.windows) {
            NSMutableArray<NSView *> *stack = [NSMutableArray arrayWithObject:window.contentView ?: [NSView new]];
            while (stack.count && !screen) {
                NSView *view = stack.lastObject;
                [stack removeLastObject];
                for (CALayer *l = layer; l && !screen; l = l.superlayer)
                    if (view.layer == l) { screen = window.screen; scale = window.backingScaleFactor; }
                [stack addObjectsFromArray:view.subviews];
            }
            if (screen) break;
        }
        if (!screen) { screen = NSScreen.mainScreen; scale = screen.backingScaleFactor; }
        hz = screen.maximumFramesPerSecond;
        points = layer.bounds.size;
    };
    if (NSThread.isMainThread) read(); else dispatch_sync(dispatch_get_main_queue(), read);
    *refresh = hz > 0 ? (double)hz : 60.0;
    if (points.width < 1 || points.height < 1 || scale <= 0) { *size = fallback; return; }
    size->width = ((uint32_t)lround(points.width * scale) + 1) & ~1u;
    size->height = ((uint32_t)lround(points.height * scale) + 1) & ~1u;
}

/* Display mode. The game's size matching the monitor's mode: the driver's
 * own swapchain, untouched (zero copy). Otherwise (Wine sizes swapchains to
 * the window): a bridged swapchain, see ready_swapchain.display. */
/* NVIDIA's VK_KHR_display present leaves work on the presenting queue that
 * completes only when the next present comes. On the application's queue
 * that work blocks the application's last fence (it waits forever at exit),
 * so monitor presents go through Ready's own queue unless
 * READY_DISPLAY_QUEUE=app. */
static bool display_private_queue(void)
{
    const char *q = getenv("READY_DISPLAY_QUEUE");
    return !(q && !strcmp(q, "app"));
}


static bool format_is_srgb(VkFormat format)
{
    return format == VK_FORMAT_B8G8R8A8_SRGB || format == VK_FORMAT_R8G8B8A8_SRGB || format == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

#define GAMUT_FN(name) PFN_vk##name name = (PFN_vk##name)d->GetDeviceProcAddr(d->device, "vk" #name)

/* The monitor-color pass: sample the game's image i, map, draw into the
 * monitor's image j (scaling with linear filtering). */
static VkResult gamut_setup(ready_swapchain *s, VkFormat app_format)
{
    device_record *d = s->device;
    GAMUT_FN(CreateSampler); GAMUT_FN(CreateImageView); GAMUT_FN(CreateRenderPass); GAMUT_FN(CreateFramebuffer);
    GAMUT_FN(CreateDescriptorSetLayout); GAMUT_FN(CreatePipelineLayout); GAMUT_FN(CreateDescriptorPool);
    GAMUT_FN(AllocateDescriptorSets); GAMUT_FN(UpdateDescriptorSets); GAMUT_FN(CreateShaderModule);
    GAMUT_FN(DestroyShaderModule); GAMUT_FN(CreateGraphicsPipelines);
    s->CmdBeginRenderPass = (PFN_vkCmdBeginRenderPass)d->GetDeviceProcAddr(d->device, "vkCmdBeginRenderPass");
    s->CmdEndRenderPass = (PFN_vkCmdEndRenderPass)d->GetDeviceProcAddr(d->device, "vkCmdEndRenderPass");
    s->CmdBindPipeline = (PFN_vkCmdBindPipeline)d->GetDeviceProcAddr(d->device, "vkCmdBindPipeline");
    s->CmdBindDescriptorSets = (PFN_vkCmdBindDescriptorSets)d->GetDeviceProcAddr(d->device, "vkCmdBindDescriptorSets");
    s->CmdPushConstants = (PFN_vkCmdPushConstants)d->GetDeviceProcAddr(d->device, "vkCmdPushConstants");
    s->CmdDraw = (PFN_vkCmdDraw)d->GetDeviceProcAddr(d->device, "vkCmdDraw");
    if (!CreateSampler || !CreateImageView || !CreateRenderPass || !CreateFramebuffer || !CreateDescriptorSetLayout ||
        !CreatePipelineLayout || !CreateDescriptorPool || !AllocateDescriptorSets || !UpdateDescriptorSets ||
        !CreateShaderModule || !DestroyShaderModule || !CreateGraphicsPipelines || !s->CmdBeginRenderPass ||
        !s->CmdEndRenderPass || !s->CmdBindPipeline || !s->CmdBindDescriptorSets || !s->CmdPushConstants || !s->CmdDraw)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkDevice device = d->device;
    const VkSamplerCreateInfo sampler_info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VkResult result = CreateSampler(device, &sampler_info, NULL, &s->sampler);
    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT, .pImmutableSamplers = &s->sampler};
    const VkDescriptorSetLayoutCreateInfo set_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &binding};
    if (result == VK_SUCCESS) result = CreateDescriptorSetLayout(device, &set_info, NULL, &s->set_layout);
    const VkPushConstantRange range = {.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT, .offset = 0, .size = 64};
    const VkPipelineLayoutCreateInfo layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &s->set_layout,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    if (result == VK_SUCCESS) result = CreatePipelineLayout(device, &layout_info, NULL, &s->pipeline_layout);
    const VkAttachmentDescription attachment = {
        .format = s->native_format, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = s->target.extent.width == s->native_extent.width && s->target.extent.height == s->native_extent.height
                      ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR};
    const VkAttachmentReference reference = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                          .colorAttachmentCount = 1, .pColorAttachments = &reference};
    const VkSubpassDependency dependency = {
        .srcSubpass = VK_SUBPASS_EXTERNAL, .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
    const VkRenderPassCreateInfo pass_info = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &attachment,
        .subpassCount = 1, .pSubpasses = &subpass, .dependencyCount = 1, .pDependencies = &dependency};
    if (result == VK_SUCCESS) result = CreateRenderPass(device, &pass_info, NULL, &s->render_pass);
    const VkImageSubresourceRange color = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    for (uint32_t j = 0; result == VK_SUCCESS && j < s->native_count; ++j) {
        const VkImageViewCreateInfo view_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = s->native_images[j], .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = s->native_format, .subresourceRange = color};
        result = CreateImageView(device, &view_info, NULL, &s->native_views[j]);
        const VkFramebufferCreateInfo framebuffer_info = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = s->render_pass, .attachmentCount = 1,
            .pAttachments = &s->native_views[j], .width = s->native_extent.width, .height = s->native_extent.height, .layers = 1};
        if (result == VK_SUCCESS) result = CreateFramebuffer(device, &framebuffer_info, NULL, &s->framebuffers[j]);
    }
    const VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, s->count};
    const VkDescriptorPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = s->count, .poolSizeCount = 1, .pPoolSizes = &pool_size};
    if (result == VK_SUCCESS) result = CreateDescriptorPool(device, &pool_info, NULL, &s->descriptor_pool);
    for (uint32_t i = 0; result == VK_SUCCESS && i < s->count; ++i) {
        const VkImageViewCreateInfo view_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = s->images[i], .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = app_format, .subresourceRange = color};
        result = CreateImageView(device, &view_info, NULL, &s->views[i]);
        const VkDescriptorSetAllocateInfo allocate = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s->descriptor_pool,
            .descriptorSetCount = 1, .pSetLayouts = &s->set_layout};
        if (result == VK_SUCCESS) result = AllocateDescriptorSets(device, &allocate, &s->sets[i]);
        if (result == VK_SUCCESS) {
            const VkDescriptorImageInfo image = {.imageView = s->views[i], .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            const VkWriteDescriptorSet write = {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->sets[i], .dstBinding = 0, .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &image};
            UpdateDescriptorSets(device, 1, &write, 0, NULL);
        }
    }
    VkShaderModule vert = VK_NULL_HANDLE, frag = VK_NULL_HANDLE;
    const VkShaderModuleCreateInfo vert_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                                .codeSize = sizeof(ready_display_vert_spv), .pCode = ready_display_vert_spv};
    const VkShaderModuleCreateInfo frag_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                                .codeSize = sizeof(ready_display_gamut_spv), .pCode = ready_display_gamut_spv};
    if (result == VK_SUCCESS) result = CreateShaderModule(device, &vert_info, NULL, &vert);
    if (result == VK_SUCCESS) result = CreateShaderModule(device, &frag_info, NULL, &frag);
    if (result == VK_SUCCESS) {
        const VkPipelineShaderStageCreateInfo stages[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vert, .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = frag, .pName = "main"}};
        const VkPipelineVertexInputStateCreateInfo vertex = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        const VkPipelineInputAssemblyStateCreateInfo assembly = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        const VkViewport viewport = {(float)s->target.offset.x, (float)s->target.offset.y,
                                     (float)s->target.extent.width, (float)s->target.extent.height, 0, 1};
        const VkRect2D scissor = s->target;
        const VkPipelineViewportStateCreateInfo viewport_state = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &viewport,
            .scissorCount = 1, .pScissors = &scissor};
        const VkPipelineRasterizationStateCreateInfo raster = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
        const VkPipelineMultisampleStateCreateInfo multisample = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        const VkPipelineColorBlendAttachmentState blend_attachment = {.colorWriteMask = 0xF};
        const VkPipelineColorBlendStateCreateInfo blend = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &blend_attachment};
        const VkGraphicsPipelineCreateInfo pipeline_info = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages,
            .pVertexInputState = &vertex, .pInputAssemblyState = &assembly, .pViewportState = &viewport_state,
            .pRasterizationState = &raster, .pMultisampleState = &multisample, .pColorBlendState = &blend,
            .layout = s->pipeline_layout, .renderPass = s->render_pass, .subpass = 0};
        result = CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &s->pipeline);
    }
    if (vert) DestroyShaderModule(device, vert, NULL);
    if (frag) DestroyShaderModule(device, frag, NULL);
    for (int r = 0; r < 3; ++r) {
        s->push[r * 4 + 0] = monitor.matrix[r * 3 + 0];
        s->push[r * 4 + 1] = monitor.matrix[r * 3 + 1];
        s->push[r * 4 + 2] = monitor.matrix[r * 3 + 2];
        s->push[r * 4 + 3] = 0.0f;
    }
    s->push[12] = format_is_srgb(app_format) ? 0.0f : 1.0f;      /* decode in the shader */
    s->push[13] = format_is_srgb(s->native_format) ? 0.0f : 1.0f; /* encode in the shader */
    s->gamut = result == VK_SUCCESS;
    return result;
}

static void gamut_destroy(ready_swapchain *s)
{
    device_record *d = s->device;
    GAMUT_FN(DestroySampler); GAMUT_FN(DestroyImageView); GAMUT_FN(DestroyRenderPass); GAMUT_FN(DestroyFramebuffer);
    GAMUT_FN(DestroyDescriptorSetLayout); GAMUT_FN(DestroyPipelineLayout); GAMUT_FN(DestroyDescriptorPool);
    GAMUT_FN(DestroyPipeline);
    if (!DestroySampler || !DestroyImageView || !DestroyRenderPass || !DestroyFramebuffer || !DestroyDescriptorSetLayout ||
        !DestroyPipelineLayout || !DestroyDescriptorPool || !DestroyPipeline) return;
    for (uint32_t i = 0; i < MAX_IMAGES; ++i) {
        if (s->framebuffers[i]) DestroyFramebuffer(d->device, s->framebuffers[i], NULL);
        if (s->native_views[i]) DestroyImageView(d->device, s->native_views[i], NULL);
        if (s->views[i]) DestroyImageView(d->device, s->views[i], NULL);
    }
    if (s->pipeline) DestroyPipeline(d->device, s->pipeline, NULL);
    if (s->descriptor_pool) DestroyDescriptorPool(d->device, s->descriptor_pool, NULL);
    if (s->render_pass) DestroyRenderPass(d->device, s->render_pass, NULL);
    if (s->pipeline_layout) DestroyPipelineLayout(d->device, s->pipeline_layout, NULL);
    if (s->set_layout) DestroyDescriptorSetLayout(d->device, s->set_layout, NULL);
    if (s->sampler) DestroySampler(d->device, s->sampler, NULL);
}

static ready_swapchain *_Atomic dtrace_swapchain;
static void dtrace_start_watchdog(void);

/* The monitor surface for a swapchain of the application: the mode that has exactly
 * the game's size when its window covers its screen, else the largest mode. Changing
 * mode ends the scan-out of the previous monitor swapchain (it cannot be handed over
 * to another surface). */
static VkSurfaceKHR display_monitor_surface(device_record *d, const VkSwapchainCreateInfoKHR *info)
{
    if (!info->surface || info->surface != display_state.app_surface) return info->surface;
    uint32_t want = display_state.default_mode;
    bool covers = true;
    (void)display_game_extent(&covers);
    if (!display_state.pinned && covers)
        for (uint32_t i = 0; i < display_state.mode_count; ++i) {
            const VkDisplayModeParametersKHR *m = &display_state.modes[i].parameters;
            if (m->visibleRegion.width != info->imageExtent.width || m->visibleRegion.height != info->imageExtent.height) continue;
            const VkDisplayModeParametersKHR *w = &display_state.modes[want].parameters;
            const bool want_matches = w->visibleRegion.width == info->imageExtent.width &&
                                      w->visibleRegion.height == info->imageExtent.height;
            if (!want_matches || m->refreshRate > w->refreshRate) want = i;
        }
    VkSurfaceKHR target = display_state.app_surface;
    if (want != display_state.default_mode) {
        if (display_state.alt_surface && display_state.alt_mode != want) {
            /* The other mode's surface is replaced: nothing may still scan out from it. */
            if (d->retired_native && d->retired_destroy) d->retired_destroy(d->device, d->retired_native, NULL);
            d->retired_native = VK_NULL_HANDLE;
            if (display_state.destroy) display_state.destroy(display_state.instance, display_state.alt_surface, NULL);
            if (display_state.active == display_state.alt_surface) display_state.active = VK_NULL_HANDLE;
            display_state.alt_surface = VK_NULL_HANDLE;
        }
        if (!display_state.alt_surface) {
            const VkDisplaySurfaceCreateInfoKHR create = {
                .sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR,
                .displayMode = display_state.modes[want].displayMode, .planeIndex = display_state.plane,
                .planeStackIndex = display_state.stack, .transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                .globalAlpha = 1.0f, .alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR,
                .imageExtent = display_state.modes[want].parameters.visibleRegion};
            const VkResult result = display_state.create(display_state.instance, &create, NULL, &display_state.alt_surface);
            if (result != VK_SUCCESS) {
                fprintf(stderr, "READY_PRESENT display mode %ux%u unavailable (result=%d): scaling instead\n",
                        info->imageExtent.width, info->imageExtent.height, result);
                display_state.alt_surface = VK_NULL_HANDLE;
                want = display_state.default_mode;
            } else {
                display_state.alt_mode = want;
            }
        }
        if (display_state.alt_surface) target = display_state.alt_surface;
    }
    if (target != display_state.active) {
        if (d->retired_native && d->retired_destroy) d->retired_destroy(d->device, d->retired_native, NULL);
        d->retired_native = VK_NULL_HANDLE;
        display_state.active = target;
        const VkDisplayModeParametersKHR *m = &display_state.modes[want].parameters;
        display_mode_refresh_mhz = m->refreshRate;
        fprintf(stderr, "READY_PRESENT display mode -> %ux%u@%.3f (game %ux%u, window covers screen=%d)\n",
                m->visibleRegion.width, m->visibleRegion.height, m->refreshRate / 1000.0, info->imageExtent.width,
                info->imageExtent.height, covers);
    }
    return target;
}

/* ------------------------------------------------------- stream counters
 * What Ready's overlay shows about how frames reach its window
 * (ReadyTelemetry stream block): the settings in use and, for every frame
 * shown, the GPU wait, the PyroWave encode (GPU timestamps), the decode and
 * present times on the Mac, the latency from the game's present and the
 * bitstream size. Ready also sets the PyroWave bitrate there, live. */

#define STREAM_BUDGET_MIN (64u * 1024u)          /* ready_pyrowave_record's bounds */
#define STREAM_BUDGET_MAX (8u * 1024u * 1024u)

static ReadyStreamPreset stream_requested(ReadyTelemetryShared *t, VkExtent2D extent)
{
    const uint32_t policy = t ? __atomic_load_n(&t->stream_policy, __ATOMIC_ACQUIRE) : 0;
    if (policy & 0x80000000u)
        return ready_stream_preset(extent.width, extent.height, policy & 0x3fffffffu,
                                   policy & 0x40000000u ? 420 : 444);
    const char *rate = getenv("READY_PYROWAVE_MBPS");
    const char *color = getenv("READY_PYROWAVE_CHROMA");
    const double value = rate ? atof(rate) : 0;
    const uint32_t asked = t ? ready_telemetry_requested_mbps(t) : 0;
    return ready_stream_preset(extent.width, extent.height, asked ? asked :
        (value >= 1 && value <= 100000 ? (uint32_t)value : 0), color && !strcmp(color, "420") ? 420 : 444);
}

static void stream_set_rate(ready_swapchain *s, ReadyStreamPreset preset)
{
    const uint32_t mbps = preset.mbps;
    s->mbps = mbps;
    s->chroma = preset.chroma;
    double budget = mbps * 1e6 / 8.0 / (s->refresh_hz > 0 ? s->refresh_hz : 60);
    if (budget < STREAM_BUDGET_MIN) budget = STREAM_BUDGET_MIN;
    if (budget > STREAM_BUDGET_MAX) budget = STREAM_BUDGET_MAX;
    s->budget = (size_t)budget;
}

static void stream_publish(ready_swapchain *s)
{
    ReadyTelemetryShared *t = s->counters;
    if (!t) return;
    const bool pyrowave = s->codec && !s->codec_failed;
    const VkExtent2D output = pyrowave ? s->output : s->extent;
    const ReadyTelemetryStreamInfo info = {
        .transport = pyrowave ? READY_STREAM_PYROWAVE : READY_STREAM_FRAMEBUFFER,
        .chroma = pyrowave ? s->chroma : 0u,
        .source_width = s->extent.width, .source_height = s->extent.height,
        .output_width = output.width, .output_height = output.height,
        .refresh_hz = s->refresh_hz, .target_mbps = pyrowave ? s->mbps : 0, .budget_bytes = pyrowave ? s->budget : 0};
    ready_telemetry_publish_stream_info(t, &info);
    s->published_transport = info.transport;
}

static void stream_publish_display(ReadyTelemetryShared *t, VkExtent2D source, VkExtent2D output, uint32_t refresh_mhz)
{
    if (!t) return;
    const ReadyTelemetryStreamInfo info = {
        .transport = READY_STREAM_DISPLAY, .source_width = source.width, .source_height = source.height,
        .output_width = output.width, .output_height = output.height, .refresh_hz = refresh_mhz / 1000.0};
    ready_telemetry_publish_stream_info(t, &info);
}

/* Timestamps around the encode, when the encode queue's family has them. */
static void stream_timer_setup(ready_swapchain *s, uint32_t family)
{
    device_record *d = s->device;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties families =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)next.next_instance(d->instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkGetPhysicalDeviceProperties properties =
        (PFN_vkGetPhysicalDeviceProperties)next.next_instance(d->instance, "vkGetPhysicalDeviceProperties");
    PFN_vkCreateQueryPool create = (PFN_vkCreateQueryPool)d->GetDeviceProcAddr(d->device, "vkCreateQueryPool");
    s->CmdResetQueryPool = (PFN_vkCmdResetQueryPool)d->GetDeviceProcAddr(d->device, "vkCmdResetQueryPool");
    s->CmdWriteTimestamp = (PFN_vkCmdWriteTimestamp)d->GetDeviceProcAddr(d->device, "vkCmdWriteTimestamp");
    s->GetQueryPoolResults = (PFN_vkGetQueryPoolResults)d->GetDeviceProcAddr(d->device, "vkGetQueryPoolResults");
    s->DestroyQueryPool = (PFN_vkDestroyQueryPool)d->GetDeviceProcAddr(d->device, "vkDestroyQueryPool");
    if (!families || !properties || !create || !s->CmdResetQueryPool || !s->CmdWriteTimestamp || !s->GetQueryPoolResults ||
        !s->DestroyQueryPool) return;
    VkQueueFamilyProperties family_properties[32];
    uint32_t count = 32;
    families(d->physical, &count, family_properties);
    if (family >= count || !family_properties[family].timestampValidBits) return;
    VkPhysicalDeviceProperties device_properties = {0};
    properties(d->physical, &device_properties);
    if (device_properties.limits.timestampPeriod <= 0) return;
    const VkQueryPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                        .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 * MAX_IMAGES};
    if (create(d->device, &pool, NULL, &s->stream_queries) != VK_SUCCESS) { s->stream_queries = VK_NULL_HANDLE; return; }
    const uint32_t bits = family_properties[family].timestampValidBits;
    s->timestamp_mask = bits >= 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
    s->timestamp_period = device_properties.limits.timestampPeriod;
}

/* The encode's GPU time for image i, once its fence signaled; 0 unknown. */
static uint32_t stream_encode_us(ready_swapchain *s, uint32_t i)
{
    if (!s->stream_queries) return 0;
    uint64_t ticks[2] = {0};
    if (s->GetQueryPoolResults(s->device->device, s->stream_queries, 2 * i, 2, sizeof(ticks), ticks, sizeof(uint64_t),
                               VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return 0;
    const double us = (double)((ticks[1] - ticks[0]) & s->timestamp_mask) * s->timestamp_period / 1000.0;
    return us > 0 && us < 1e7 ? (uint32_t)us : 0;
}

/* Metal may report a drawable while the worker is still measuring decode.
 * The last of the two callbacks publishes once. Neither waits for the other.
 * No pointer to a potentially retired swapchain escapes to Metal. */
@interface ReadyDrawableSample : NSObject {
@public
    NSData *lease;
    ReadyAVClock *av;
    ReadyStreamTiming timing;
    uint64_t shown, callback;
    atomic_bool arrived;
}
@end
@implementation ReadyDrawableSample
@end

static void stream_arrive(ReadyDrawableSample *sample)
{
    if (!atomic_exchange_explicit(&sample->arrived, true, memory_order_acq_rel)) return;
    ReadyTelemetryShared *mapping = (ReadyTelemetryShared *)sample->lease.bytes;
    if (!readyStreamOwner(mapping)) return;
    sample->timing.shown = sample->shown;
    sample->timing.callback = sample->callback;
    ReadyTelemetryStreamFrame frame = readyStreamFinish(sample->av, &sample->timing);
    ready_telemetry_metal_result(mapping, &frame);
}

static void stream_track(ReadyDrawableSample *sample, id<CAMetalDrawable> drawable)
{
    if (!sample || !drawable) return;
    [drawable addPresentedHandler:^(id<MTLDrawable> output) {
        sample->callback = now_ns();
        sample->shown = output.presentedTime > 0 ? (uint64_t)(output.presentedTime * 1.0e9) : 0;
        stream_arrive(sample);
    }];
}

static void stream_frame(ReadyDrawableSample *sample, ready_swapchain *s, uint32_t i, ReadyStreamTiming timing)
{
    if (!sample) return;
    // The encoder publishes its policy at record time. An older decoded
    // frame can finish after the next policy change and must not republish it.
    if (!timing.bytes && s->published_transport != READY_STREAM_FRAMEBUFFER) stream_publish(s);
    sample->lease = s->counterLease;
    sample->av = s->av;
    timing.begin = s->present_ns[i];
    timing.trace = s->traceStream;
    timing.encodeUs = timing.bytes ? stream_encode_us(s, i) : 0;
    sample->timing = timing;
    stream_arrive(sample);
}

static void add_native_present_layers(device_record *d, const char *path,
                                      VkSwapchainKHR swapchain, VkFormat format, VkExtent2D extent)
{
    native_layers_record *entry = calloc(1, sizeof(*entry));
    if (!entry) return;
    entry->layers = ready_native_present_layers_create(path, d->device, d->GetDeviceProcAddr,
        &d->memory, swapchain, format, extent, d->queue_family, NULL, 0);
    if (!entry->layers) { free(entry); return; }
    entry->swapchain = swapchain;
    pthread_mutex_lock(&d->queue_lock);
    entry->next = d->present_layers;
    d->present_layers = entry;
    atomic_store(&d->has_present_layers, true);
    pthread_mutex_unlock(&d->queue_lock);
    fprintf(stderr, "READY_PRESENT direct layers attached to native swapchain %ux%u\n", extent.width, extent.height);
}

static void remove_native_present_layers(device_record *d, VkSwapchainKHR swapchain)
{
    if (!d || !atomic_load(&d->has_present_layers)) return;
    pthread_mutex_lock(&d->queue_lock);
    native_layers_record *entry = NULL;
    for (native_layers_record **link = &d->present_layers; *link; link = &(*link)->next) {
        if ((*link)->swapchain != swapchain) continue;
        entry = *link;
        *link = entry->next;
        break;
    }
    atomic_store(&d->has_present_layers, d->present_layers != NULL);
    pthread_mutex_unlock(&d->queue_lock);
    if (entry) {
        ready_native_present_layers_destroy(entry->layers);
        free(entry);
    }
}

static ReadyNativePresentLayers *native_layers_for(device_record *d, const VkPresentInfoKHR *info)
{
    if (info->swapchainCount != 1 || !atomic_load(&d->has_present_layers)) return NULL;
    native_layers_record *entry = d->present_layers;
    while (entry && entry->swapchain != info->pSwapchains[0]) entry = entry->next;
    ReadyNativePresentLayers *layers = entry ? entry->layers : NULL;
    return layers;
}

static VkResult create_display_swapchain(device_record *d, VkDevice device, const VkSwapchainCreateInfoKHR *app_info,
                                         const VkAllocationCallbacks *allocator, VkSwapchainKHR *output)
{
    /* From here on the surface is the monitor's (the mode chosen for this size). */
    VkSwapchainCreateInfoKHR monitor_info = *app_info;
    monitor_info.surface = display_monitor_surface(d, app_info);
    const VkSwapchainCreateInfoKHR *info = &monitor_info;
    PFN_vkCreateSwapchainKHR create = (PFN_vkCreateSwapchainKHR)d->GetDeviceProcAddr(device, "vkCreateSwapchainKHR");
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR caps_fn = (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)
        native_instance_fn("vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    VkSurfaceCapabilitiesKHR caps = {0};
    if (!create || !caps_fn || caps_fn(d->physical, info->surface, &caps) != VK_SUCCESS) return VK_ERROR_SURFACE_LOST_KHR;
    const VkExtent2D mode = caps.currentExtent;
    /* The monitor's format: the application's when the display has it, else an
     * sRGB (or UNORM) format the display has; the blit then converts. */
    VkFormat native_format = info->imageFormat;
    VkColorSpaceKHR native_space = info->imageColorSpace;
    bool format_native = false;
    {
        PFN_vkGetPhysicalDeviceSurfaceFormatsKHR formats_fn = (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)
            native_instance_fn("vkGetPhysicalDeviceSurfaceFormatsKHR");
        VkSurfaceFormatKHR have[32];
        uint32_t n = 32;
        if (!formats_fn || formats_fn(d->physical, info->surface, &n, have) < 0) n = 0;
        for (uint32_t f = 0; f < n; ++f)
            if (have[f].format == info->imageFormat && have[f].colorSpace == info->imageColorSpace) format_native = true;
        if (!format_native) {
            const bool srgb = info->imageFormat == VK_FORMAT_B8G8R8A8_SRGB || info->imageFormat == VK_FORMAT_R8G8B8A8_SRGB ||
                              info->imageFormat == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
            static const VkFormat srgb_pick[] = {VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_A8B8G8R8_SRGB_PACK32};
            static const VkFormat unorm_pick[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_A8B8G8R8_UNORM_PACK32};
            const VkFormat *pick = srgb ? srgb_pick : unorm_pick;
            for (uint32_t k = 0; k < 3 && native_format == info->imageFormat; ++k)
                for (uint32_t f = 0; f < n; ++f)
                    if (have[f].format == pick[k] && have[f].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                        native_format = pick[k];
                        native_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
                        break;
                    }
        }
    }
    fprintf(stderr, "READY_PRESENT display_swapchain request format=%d colorspace=%d usage=%#x extent=%ux%u composite=%#x transform=%#x\n",
            info->imageFormat, info->imageColorSpace, info->imageUsage, info->imageExtent.width, info->imageExtent.height,
            info->compositeAlpha, info->preTransform);
    {
        PFN_vkGetPhysicalDeviceSurfaceFormatsKHR formats_fn = (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)
            native_instance_fn("vkGetPhysicalDeviceSurfaceFormatsKHR");
        VkSurfaceFormatKHR formats[32];
        uint32_t n = 32;
        if (formats_fn && formats_fn(d->physical, info->surface, &n, formats) >= 0) {
            fprintf(stderr, "READY_PRESENT display_surface_formats");
            for (uint32_t f = 0; f < n; ++f) fprintf(stderr, " %d/%d", formats[f].format, formats[f].colorSpace);
            fprintf(stderr, "\n");
        }
    }
    const bool gamut = monitor.map && info->imageColorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    if (format_native && !gamut && mode.width == info->imageExtent.width && mode.height == info->imageExtent.height) {
        /* The driver only knows its own swapchains, and only on this surface. */
        const ready_swapchain *old = (const ready_swapchain *)(uintptr_t)app_info->oldSwapchain;
        if ((old && old->magic == SWAPCHAIN_MAGIC) || info->surface != app_info->surface)
            monitor_info.oldSwapchain = VK_NULL_HANDLE;
        {
            /* What the monitor's surface really offers, and READY_DISPLAY_DIRECT_MODE=immediate|mailbox|fifo|fifo_relaxed
             * to replace the game's mode on the driver's own swapchain (diagnostic). */
            PFN_vkGetPhysicalDeviceSurfacePresentModesKHR modes_fn = (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)
                native_instance_fn("vkGetPhysicalDeviceSurfacePresentModesKHR");
            VkPresentModeKHR have[16];
            uint32_t n = 16;
            if (modes_fn && modes_fn(d->physical, info->surface, &n, have) >= 0) {
                fprintf(stderr, "READY_PRESENT display_present_modes");
                for (uint32_t k = 0; k < n; ++k) fprintf(stderr, " %d", have[k]);
                fprintf(stderr, " (game asks %d)\n", info->presentMode);
            } else n = 0;
            /* Automatic presentation on the driver's own swapchain (ReadyAutoPresent.h): with
             * VSync off the newest frame at each refresh. The monitor's driver may lack MAILBOX;
             * FIFO_LATEST_READY is the same without tearing. */
            const VkPresentModeKHR want = effective_mode(ready_presentation_policy(), info->presentMode);
            if (want != info->presentMode) {
                bool offered = false, latest = false;
                for (uint32_t k = 0; k < n; ++k) {
                    offered |= have[k] == want;
                    latest |= have[k] == VK_PRESENT_MODE_FIFO_LATEST_READY_KHR;
                }
                const VkPresentModeKHR chosen = offered ? want :
                    want == VK_PRESENT_MODE_MAILBOX_KHR && latest ? VK_PRESENT_MODE_FIFO_LATEST_READY_KHR : info->presentMode;
                if (chosen != info->presentMode)
                    fprintf(stderr, "READY_PRESENT display direct automatic game=%s mode=%d\n",
                            ready_present_mode_name(info->presentMode), chosen);
                monitor_info.presentMode = chosen;
            }
            const char *force = getenv("READY_DISPLAY_DIRECT_MODE");
            if (force) {
                const VkPresentModeKHR mode = !strcmp(force, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR :
                                              !strcmp(force, "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR :
                                              !strcmp(force, "fifo_relaxed") ? VK_PRESENT_MODE_FIFO_RELAXED_KHR : VK_PRESENT_MODE_FIFO_KHR;
                monitor_info.presentMode = mode;
                fprintf(stderr, "READY_PRESENT display direct mode forced %d\n", mode);
            }
        }
        const char *layers = getenv("READY_DISPLAY_LIBRARY_LAYERS_MODEL");
        if (layers && layers[0] && (caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
            info->imageArrayLayers == 1 && !(info->flags & (VK_SWAPCHAIN_CREATE_PROTECTED_BIT_KHR |
                                                            VK_SWAPCHAIN_CREATE_DEFERRED_MEMORY_ALLOCATION_BIT_KHR)))
            monitor_info.imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        else layers = NULL;
        const VkResult result = create(device, info, allocator, output);
        const bool private_queue = result == VK_SUCCESS && display_private_queue() && d->queue;
        if (private_queue) atomic_store(&display_direct_device, d);
        if (private_queue && layers) {
            bool accessible = info->imageSharingMode != VK_SHARING_MODE_CONCURRENT;
            for (uint32_t index = 0; !accessible && index < info->queueFamilyIndexCount; ++index)
                accessible = info->pQueueFamilyIndices[index] == d->queue_family;
            if (accessible) add_native_present_layers(d, layers, *output, info->imageFormat, mode);
        }
        if (private_queue) direct_reflex_create(d, *output, info->minImageCount);
        if (result == VK_SUCCESS) stream_publish_display(ready_telemetry_shared(), info->imageExtent, mode, atomic_load(&display_mode_refresh_mhz));
        fprintf(stderr, "READY_PRESENT display_swapchain direct %ux%u mode=%d private_queue=%d result=%d\n", mode.width, mode.height,
                info->presentMode, private_queue, result);
        return result;
    }
    ready_swapchain *s = calloc(1, sizeof(*s));
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->magic = SWAPCHAIN_MAGIC;
    s->counters = ready_telemetry_writer_open(getenv(READY_TELEMETRY_ENVIRONMENT));
    s->device = d;
    s->display = true;
    s->extent = info->imageExtent;
    s->native_extent = mode;
    s->target = display_fit(s->extent, mode);
    s->CmdClearColorImage = (PFN_vkCmdClearColorImage)d->GetDeviceProcAddr(device, "vkCmdClearColorImage");
    {
        const uint32_t mhz = atomic_load(&display_mode_refresh_mhz);
        s->refresh_ns = mhz ? (uint64_t)(1e12 / mhz) : UINT64_C(16666667);
        s->created_ns = now_ns();
        for (uint32_t k = 0; k < MAX_IMAGES; ++k) s->image_timing[k] = -1;
    }
    s->format = info->imageFormat;
    s->mode = info->presentMode;
    s->count = info->minImageCount < 2 ? 2 : info->minImageCount > MAX_IMAGES ? MAX_IMAGES : info->minImageCount;
    s->NativeAcquire = (PFN_vkAcquireNextImageKHR)d->GetDeviceProcAddr(device, "vkAcquireNextImageKHR");
    s->NativePresent = (PFN_vkQueuePresentKHR)d->GetDeviceProcAddr(device, "vkQueuePresentKHR");
    s->NativeDestroy = (PFN_vkDestroySwapchainKHR)d->GetDeviceProcAddr(device, "vkDestroySwapchainKHR");
    s->CmdBlitImage = (PFN_vkCmdBlitImage)d->GetDeviceProcAddr(device, "vkCmdBlitImage");
    s->DestroySemaphore = (PFN_vkDestroySemaphore)d->GetDeviceProcAddr(device, "vkDestroySemaphore");
    PFN_vkCreateSemaphore create_semaphore = (PFN_vkCreateSemaphore)d->GetDeviceProcAddr(device, "vkCreateSemaphore");
    PFN_vkGetSwapchainImagesKHR images_fn = (PFN_vkGetSwapchainImagesKHR)d->GetDeviceProcAddr(device, "vkGetSwapchainImagesKHR");
    VkResult result = s->NativeAcquire && s->NativePresent && s->NativeDestroy && s->CmdBlitImage &&
                      s->DestroySemaphore && create_semaphore && images_fn ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
    /* The monitor's swapchain: FIFO unless the driver offers what was asked. */
    VkSwapchainCreateInfoKHR native_info = *info;
    native_info.pNext = NULL;
    native_info.flags = 0;
    native_info.imageExtent = mode;
    native_info.imageFormat = native_format;
    native_info.imageColorSpace = native_space;
    native_info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    native_info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    native_info.queueFamilyIndexCount = 0;
    native_info.pQueueFamilyIndices = NULL;
    native_info.minImageCount = info->minImageCount < caps.minImageCount ? caps.minImageCount : info->minImageCount;
    native_info.oldSwapchain = d->retired_native;
    /* READY_DISPLAY_PRESENT_MODE=immediate: no refresh cap (benchmarks), when
     * the driver offers it on displays (NVIDIA does, RADV does not). */
    const char *present_env = getenv("READY_DISPLAY_PRESENT_MODE");
    if (present_env && !strcmp(present_env, "immediate")) native_info.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    if (atomic_exchange(&display_guard.fresh, false) && d->retired_native && d->retired_destroy) {
        /* A fresh mode set was asked for (link guard): the retired monitor swapchain is neither
         * reused nor handed over, so that the driver programs the output again. */
        if (d->queue_shared) pthread_mutex_lock(&d->queue_lock);
        if (d->DeviceWaitIdle) (void)d->DeviceWaitIdle(d->device);
        if (d->queue_shared) pthread_mutex_unlock(&d->queue_lock);
        d->retired_destroy(d->device, d->retired_native, NULL);
        d->retired_native = VK_NULL_HANDLE;
        native_info.oldSwapchain = VK_NULL_HANDLE;
        fprintf(stderr, "READY_PRESENT display fresh mode set: the previous monitor swapchain was destroyed first\n");
    }
    const bool reuse = result == VK_SUCCESS && d->retired_native && d->retired_surface == native_info.surface &&
                       d->retired_extent.width == native_info.imageExtent.width &&
                       d->retired_extent.height == native_info.imageExtent.height &&
                       d->retired_format == native_info.imageFormat && d->retired_space == native_info.imageColorSpace &&
                       (d->retired_mode == native_info.presentMode ||
                        (d->retired_mode == VK_PRESENT_MODE_FIFO_KHR && native_info.presentMode != VK_PRESENT_MODE_IMMEDIATE_KHR)) &&
                       d->retired_min_images >= native_info.minImageCount;
    if (reuse) {
        /* The same monitor swapchain serves the new application swapchain. */
        s->native = d->retired_native;
        native_info.presentMode = d->retired_mode;
        native_info.minImageCount = d->retired_min_images;
        d->retired_native = VK_NULL_HANDLE;
        fprintf(stderr, "READY_PRESENT display_swapchain monitor swapchain reused (%ux%u)\n", native_info.imageExtent.width,
                native_info.imageExtent.height);
    } else if (result == VK_SUCCESS) {
        result = create(device, &native_info, NULL, &s->native);
        if (result != VK_SUCCESS && native_info.presentMode != VK_PRESENT_MODE_FIFO_KHR) {
            native_info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
            result = create(device, &native_info, NULL, &s->native);
        }
    }
    s->native_surface = native_info.surface;
    s->native_space = native_info.imageColorSpace;
    s->native_mode = native_info.presentMode;
    s->native_min_images = native_info.minImageCount;
    if (result == VK_SUCCESS && !reuse && d->retired_native) {
        s->retired = d->retired_native; /* destroyed by present_display once replaced on screen */
        d->retired_native = VK_NULL_HANDLE;
    }
    s->native_count = MAX_IMAGES;
    if (result == VK_SUCCESS) result = images_fn(device, s->native, &s->native_count, s->native_images);
    if (result == VK_INCOMPLETE) result = VK_SUCCESS;
    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = d->queue_family,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    if (result == VK_SUCCESS) result = d->CreateCommandPool(d->device, &pool_info, NULL, &s->pool);
    VkCommandBufferAllocateInfo command_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = s->count};
    if (result == VK_SUCCESS) result = d->AllocateCommandBuffers(d->device, &command_info, s->commands);
    for (uint32_t i = 0; result == VK_SUCCESS && i < s->count; ++i) {
        const VkImageCreateInfo image_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .flags = (info->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
            .imageType = VK_IMAGE_TYPE_2D, .format = info->imageFormat,
            .extent = {s->extent.width, s->extent.height, 1}, .mipLevels = 1,
            .arrayLayers = info->imageArrayLayers ? info->imageArrayLayers : 1, .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = info->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | (gamut ? VK_IMAGE_USAGE_SAMPLED_BIT : 0),
            .sharingMode = info->imageSharingMode, .queueFamilyIndexCount = info->queueFamilyIndexCount,
            .pQueueFamilyIndices = info->pQueueFamilyIndices, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        result = d->CreateImage(d->device, &image_info, NULL, &s->images[i]);
        VkMemoryRequirements requirements = {0};
        if (result == VK_SUCCESS) d->GetImageMemoryRequirements(d->device, s->images[i], &requirements);
        const uint32_t type = memory_type(d, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        if (result == VK_SUCCESS && type == UINT32_MAX) result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                               .allocationSize = requirements.size, .memoryTypeIndex = type};
        if (result == VK_SUCCESS) result = d->AllocateMemory(d->device, &allocate, NULL, &s->image_memory[i]);
        if (result == VK_SUCCESS) result = d->BindImageMemory(d->device, s->images[i], s->image_memory[i], 0);
        const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                                              .flags = VK_FENCE_CREATE_SIGNALED_BIT};
        if (result == VK_SUCCESS) result = d->CreateFence(d->device, &fence_info, NULL, &s->fences[i]);
        const VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (result == VK_SUCCESS) result = create_semaphore(d->device, &semaphore_info, NULL, &s->acquired[i]);
        if (result == VK_SUCCESS) result = create_semaphore(d->device, &semaphore_info, NULL, &s->blitted[i]);
        const VkFenceCreateInfo signaled = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
        if (result == VK_SUCCESS) result = d->CreateFence(d->device, &signaled, NULL, &s->acq_fence[i]);
    }
    {
        const char *m = getenv("READY_DISPLAY_ACQUIRE");
        s->acquire_mode = m && !strcmp(m, "cpu") ? 2 : m && !strcmp(m, "fence") ? 1 : 0;
        s->private_present = display_private_queue() && d->queue;
    }
    s->native_format = native_format;
    if (result == VK_SUCCESS && gamut) {
        result = gamut_setup(s, info->imageFormat);
        if (result != VK_SUCCESS) fprintf(stderr, "READY_DISPLAY gamut pipeline failed (%d)\n", result);
    }
    fprintf(stderr, "READY_PRESENT display_swapchain bridged gamut=%d game=%ux%u format=%d monitor=%ux%u format=%d images=%u/%u mode=%d result=%d target=%ux%u+%d+%d\n",
            s->gamut, s->extent.width, s->extent.height, info->imageFormat, mode.width, mode.height, native_format, s->count,
            s->native_count, native_info.presentMode, result, s->target.extent.width, s->target.extent.height,
            s->target.offset.x, s->target.offset.y);
    if (result != VK_SUCCESS) { free_swapchain(s); return result; }
    /* Reflex on the monitor path: GPU timestamps around the copy to the monitor (its start is
     * the end of the game's work) and a serial worker that waits for the copy. */
    stream_timer_setup(s, d->queue_family);
    if (!s->worker) s->worker = (__bridge_retained void *)dispatch_queue_create("app.ready.display.latency", DISPATCH_QUEUE_SERIAL);
    display_guard_start(display_chosen_name);
    s->guarded = true;
    *output = (VkSwapchainKHR)(uintptr_t)s;
    stream_publish_display(s->counters, s->extent, s->target.extent, atomic_load(&display_mode_refresh_mhz));
    if (dtrace_enabled()) {
        static pthread_once_t once = PTHREAD_ONCE_INIT;
        const VkFenceCreateInfo probe_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        (void)d->CreateFence(d->device, &probe_info, NULL, &s->probe_fence);
        (void)d->CreateFence(d->device, &probe_info, NULL, &s->probe_fence2);
        atomic_store(&dtrace_swapchain, s);
        pthread_once(&once, dtrace_start_watchdog);
    }
    return VK_SUCCESS;
}

/* Bridged display present: blit image i (scaled) into the next monitor
 * image on the application's present queue, then present that. */
static void *dtrace_watchdog(void *unused)
{
    (void)unused;
    uint64_t last = 0, still = 0;
    for (;;) {
        sleep(1);
        ready_swapchain *s = atomic_load(&dtrace_swapchain);
        const uint64_t now = atomic_load(&stat_presented);
        if (!s || now != last || now == 0) { last = now; still = 0; continue; }
        ++still;
        device_record *d = s->device;
        if (still == 4 || still == 6 || still == 8 || still == 10 || still == 30) {
            fprintf(stderr, "READY_DTRACE watchdog stalled frame=%llu seconds=%llu", (unsigned long long)now, (unsigned long long)still);
            for (uint32_t i = 0; i < s->count; ++i)
                fprintf(stderr, " fence%u=%d", i, d->GetFenceStatus(d->device, s->fences[i]));
            if (s->acquire_mode)
                for (uint32_t i = 0; i < s->count; ++i)
                    fprintf(stderr, " acq%u=%d", i, d->GetFenceStatus(d->device, s->acq_fence[i]));
            fprintf(stderr, " last_j=%u private=%d\n", s->last_j, s->private_present);
        }
        const char *probe = getenv("READY_DTRACE_PROBE");
        if (still == 5 && probe && strchr(probe, 's')) {
            PFN_vkGetSwapchainStatusKHR status = (PFN_vkGetSwapchainStatusKHR)d->GetDeviceProcAddr(d->device, "vkGetSwapchainStatusKHR");
            fprintf(stderr, "READY_DTRACE probe swapchain_status=%d\n", status ? status(d->device, s->native) : -999);
        }
        if (still == 7 && probe && strchr(probe, 'a')) {
            uint32_t j = UINT32_MAX;
            VkResult r = s->NativeAcquire(d->device, s->native, 0, VK_NULL_HANDLE, s->probe_fence, &j);
            fprintf(stderr, "READY_DTRACE probe acquire0=%d j=%u\n", r, j);
        }
        if (still == 9 && probe && strchr(probe, 'w')) {
            uint32_t j = UINT32_MAX;
            VkResult r = s->NativeAcquire(d->device, s->native, UINT64_C(500000000), VK_NULL_HANDLE, s->probe_fence2, &j);
            fprintf(stderr, "READY_DTRACE probe acquire500ms=%d j=%u\n", r, j);
        }
    }
    return NULL;
}

static void dtrace_start_watchdog(void)
{
    pthread_t t;
    if (pthread_create(&t, NULL, dtrace_watchdog, NULL) == 0) pthread_detach(t);
}

static pthread_mutex_t *shared_lock(device_record *d, VkQueue queue);
static void pd_fail(const char *step, VkResult result)
{
    static _Atomic uint32_t reported;
    if (atomic_fetch_add(&reported, 1) < 40) fprintf(stderr, "READY_PRESENT display step=%s result=%d\n", step, result);
}

/* Reflex bookkeeping (see "latency" below). */
static bool lat_encode_times(ready_swapchain *s, uint32_t i, uint64_t *game_end, uint64_t *encode_end);
static void lat_gpu_done(ready_swapchain *s, uint64_t id, uint64_t game_end, uint64_t encode_end);
static void lat_shown(ready_swapchain *s, uint64_t id, uint64_t shown);
static void lat_on_screen(struct latency_state *l, uint64_t id, uint64_t presented);
static VkResult present_display(ready_swapchain *s, VkQueue queue, uint32_t i, uint32_t wait_count, const VkSemaphore *waits,
                                uint64_t latency_id)
{
    device_record *d = s->device;
    /* latency_id: the frame for Reflex (lat_present); the application's present id itself is
     * completed by the caller and never forwarded to the monitor's swapchain. */
    uint32_t j = 0;
    const bool trace = dtrace_enabled();
    const unsigned long long frame = (unsigned long long)atomic_load(&stat_presented);
    if (trace) fprintf(stderr, "READY_DTRACE tid=%llu pd frame=%llu i=%u acquire begin\n", (unsigned long long)dtrace_tid(), frame, i);
    VkFence acq_fence = VK_NULL_HANDLE;
    if (s->acquire_mode) {
        /* Slot i's previous acquire finished before its blit did (acquire_image waited for that). */
        (void)d->WaitForFences(d->device, 1, &s->acq_fence[i], VK_TRUE, UINT64_C(1000000000));
        (void)d->ResetFences(d->device, 1, &s->acq_fence[i]);
        acq_fence = s->acq_fence[i];
    }
    VkResult result = s->NativeAcquire(d->device, s->native, UINT64_MAX, s->acquire_mode == 2 ? VK_NULL_HANDLE : s->acquired[i], acq_fence, &j);
    if (trace) fprintf(stderr, "READY_DTRACE tid=%llu pd frame=%llu acquire end=%d j=%u\n", (unsigned long long)dtrace_tid(), frame, result, j);
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) { pd_fail("acquire", result); return result; }
    s->last_j = j;
    if (s->acquire_mode == 2) {
        /* The image is waited for here, so the application's queue never holds a
         * wait that only the presentation engine can satisfy. */
        const uint64_t w0 = now_ns();
        VkResult w = d->WaitForFences(d->device, 1, &s->acq_fence[i], VK_TRUE, UINT64_C(2000000000));
        const uint64_t wus = (now_ns() - w0) / 1000;
        static _Atomic uint64_t slow;
        if (w != VK_SUCCESS || (wus > 20000 && atomic_fetch_add(&slow, 1) < 20))
            fprintf(stderr, "READY_PRESENT display acquire_fence wait=%d us=%llu frame=%llu j=%u\n", w, (unsigned long long)wus, frame, j);
    }
    result = d->ResetFences(d->device, 1, &s->fences[i]);
    if (result == VK_SUCCESS) result = d->ResetCommandBuffer(s->commands[i], 0);
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (result == VK_SUCCESS) result = d->BeginCommandBuffer(s->commands[i], &begin);
    if (result != VK_SUCCESS) { pd_fail("record", result); return result; }
    const bool timed = latency_id && s->stream_queries && s->worker;
    if (timed) {
        s->CmdResetQueryPool(s->commands[i], s->stream_queries, 2 * i, 2);
        s->CmdWriteTimestamp(s->commands[i], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s->stream_queries, 2 * i);
    }
    if (s->gamut) {
        /* Monitor color pass: game image -> shader (sRGB -> panel primaries) -> monitor image. */
        const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier to_read = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT, .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = s->images[i], .subresourceRange = range};
        d->CmdPipelineBarrier(s->commands[i], VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                              0, NULL, 0, NULL, 1, &to_read);
        static const VkClearValue black = {.color = {.float32 = {0.0f, 0.0f, 0.0f, 1.0f}}};
        const VkRenderPassBeginInfo pass = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = s->render_pass, .framebuffer = s->framebuffers[j],
            .renderArea = {{0, 0}, s->native_extent}, .clearValueCount = 1, .pClearValues = &black};
        s->CmdBeginRenderPass(s->commands[i], &pass, VK_SUBPASS_CONTENTS_INLINE);
        s->CmdBindPipeline(s->commands[i], VK_PIPELINE_BIND_POINT_GRAPHICS, s->pipeline);
        s->CmdBindDescriptorSets(s->commands[i], VK_PIPELINE_BIND_POINT_GRAPHICS, s->pipeline_layout, 0, 1, &s->sets[i], 0, NULL);
        s->CmdPushConstants(s->commands[i], s->pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(s->push), s->push);
        s->CmdDraw(s->commands[i], 3, 1, 0, 0);
        s->CmdEndRenderPass(s->commands[i]);
        VkImageMemoryBarrier back = to_read;
        back.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        back.dstAccessMask = 0;
        back.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        back.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        d->CmdPipelineBarrier(s->commands[i], VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                              0, NULL, 0, NULL, 1, &back);
    } else {
        const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier before[2] = {
            {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
             .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT, .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
             .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
             .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = s->images[i], .subresourceRange = range},
            {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0,
             .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
             .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
             .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = s->native_images[j], .subresourceRange = range}};
        d->CmdPipelineBarrier(s->commands[i], VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                              0, NULL, 0, NULL, 2, before);
        const VkImageBlit region = {
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .srcOffsets = {{0, 0, 0}, {(int32_t)s->extent.width, (int32_t)s->extent.height, 1}},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .dstOffsets = {{s->target.offset.x, s->target.offset.y, 0},
                           {s->target.offset.x + (int32_t)s->target.extent.width,
                            s->target.offset.y + (int32_t)s->target.extent.height, 1}}};
        if (s->CmdClearColorImage &&
            (s->target.extent.width != s->native_extent.width || s->target.extent.height != s->native_extent.height)) {
            static const VkClearColorValue black = {.float32 = {0.0f, 0.0f, 0.0f, 1.0f}};
            s->CmdClearColorImage(s->commands[i], s->native_images[j], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        }
        s->CmdBlitImage(s->commands[i], s->images[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->native_images[j],
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_LINEAR);
        VkImageMemoryBarrier after[2] = {before[0], before[1]};
        after[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        after[0].dstAccessMask = 0;
        after[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        after[0].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        after[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        after[1].dstAccessMask = 0;
        after[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        after[1].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        d->CmdPipelineBarrier(s->commands[i], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                              0, NULL, 0, NULL, 2, after);
    }
    if (timed) s->CmdWriteTimestamp(s->commands[i], VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s->stream_queries, 2 * i + 1);
    result = d->EndCommandBuffer(s->commands[i]);
    if (result != VK_SUCCESS) { pd_fail("end", result); return result; }
    VkSemaphore wait_list[17];
    VkPipelineStageFlags stages[17];
    uint32_t count = 0;
    for (uint32_t w = 0; w < wait_count && count < 16; ++w) {
        wait_list[count] = waits[w];
        stages[count++] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    }
    if (s->acquire_mode != 2) {
        wait_list[count] = s->acquired[i];
        stages[count++] = s->gamut ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = count, .pWaitSemaphores = wait_list,
        .pWaitDstStageMask = stages, .commandBufferCount = 1, .pCommandBuffers = &s->commands[i],
        .signalSemaphoreCount = 1, .pSignalSemaphores = &s->blitted[i]};
    if (s->private_present) {
        /* Blit and monitor present on Ready's own queue: the display driver's
         * present work then never sits in front of the application's work. */
        queue = d->queue;
        pthread_mutex_lock(&d->queue_lock);
    }
    result = d->QueueSubmit(queue, 1, &submit, s->fences[i]);
    if (result != VK_SUCCESS) {
        if (s->private_present) pthread_mutex_unlock(&d->queue_lock);
        pd_fail("submit", result); return result;
    }
    s->last_queue = queue;
    s->last_lock = s->private_present ? &d->queue_lock : shared_lock(d, queue);
    /* The application's present id stays with the layer: the monitor's
     * swapchain is created without present-id/wait usage (the application may
     * have enabled only VK_KHR_present_id2), and waits on the application's
     * handle are answered by present_wait_ours below. */
    const VkPresentInfoKHR present = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .pNext = NULL,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s->blitted[i],
        .swapchainCount = 1, .pSwapchains = &s->native, .pImageIndices = &j};
    if (trace) fprintf(stderr, "READY_DTRACE tid=%llu pd frame=%llu present begin j=%u\n", (unsigned long long)dtrace_tid(), frame, j);
    result = s->NativePresent(queue, &present);
    if (s->private_present) pthread_mutex_unlock(&d->queue_lock);
    if (result < 0 && result != VK_ERROR_OUT_OF_DATE_KHR && result != VK_ERROR_SURFACE_LOST_KHR && result != VK_ERROR_DEVICE_LOST &&
        s->retired && !s->retired_presents) {
        /* The first present of a swapchain created from a retired one failed:
         * the driver does not hand the display over. Free it now; this
         * swapchain is recreated by the application on the error, and later
         * ones are never created next to a retired one. */
        fprintf(stderr, "READY_PRESENT display takeover refused by the driver (result=%d); monitor swapchains are no longer retired\n", result);
        d->takeover_refused = true;
        s->NativeDestroy(d->device, s->retired, NULL);
        s->retired = VK_NULL_HANDLE;
    }
    if (result >= VK_SUCCESS && s->retired && ++s->retired_presents >= 2) {
        s->NativeDestroy(d->device, s->retired, NULL);
        s->retired = VK_NULL_HANDLE;
        fprintf(stderr, "READY_PRESENT display previous monitor swapchain destroyed after takeover\n");
    }
    if (trace) fprintf(stderr, "READY_DTRACE tid=%llu pd frame=%llu present end=%d\n", (unsigned long long)dtrace_tid(), frame, result);
    gputime_frame();
    atomic_fetch_add(&stat_presented, 1);
    if (timed && result >= VK_SUCCESS) {
        VkFence fence = s->fences[i];
        dispatch_async((__bridge dispatch_queue_t)s->worker, ^{
            device_record *owner = s->device;
            if (owner->WaitForFences(owner->device, 1, &fence, VK_TRUE, UINT64_C(1000000000)) != VK_SUCCESS) return;
            uint64_t game_end = 0, copy_end = 0;
            if (!lat_encode_times(s, i, &game_end, &copy_end)) game_end = copy_end = now_ns();
            lat_gpu_done(s, latency_id, game_end, copy_end);
            lat_shown(s, latency_id, copy_end);
            struct latency_state *state = atomic_load(&s->lat);
            if (state) lat_on_screen(state, latency_id, copy_end); /* handed to the monitor's swapchain */
        });
    }
    if (result < 0) pd_fail("present", result);
    return result == VK_SUBOPTIMAL_KHR ? VK_SUCCESS : result;
}

static VKAPI_ATTR VkResult VKAPI_CALL create_swapchain(VkDevice device, const VkSwapchainCreateInfoKHR *info,
                                                       const VkAllocationCallbacks *allocator, VkSwapchainKHR *output)
{
    device_record *d = find_device(device);
    ready_surface *surface = info ? surface_from(info->surface) : NULL;
    if (d && info && !surface) return create_display_swapchain(d, device, info, allocator, output);
    (void)allocator;
    if (!d || !surface || !d->queue) return VK_ERROR_INITIALIZATION_FAILED;
    if (surface->monitor) return create_port_swapchain(d, surface, info, output);
    if (info->minImageCount > MAX_IMAGES) return VK_ERROR_INITIALIZATION_FAILED;
    if (info->imageFormat != VK_FORMAT_B8G8R8A8_UNORM && info->imageFormat != VK_FORMAT_B8G8R8A8_SRGB)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    ready_swapchain *s = calloc(1, sizeof(*s));
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->magic = SWAPCHAIN_MAGIC;
    s->counters = ready_telemetry_writer_open(getenv(READY_TELEMETRY_ENVIRONMENT));
    if (s->counters) {
        ReadyAVClock *clock = readyAVClockMap(getenv(READY_TELEMETRY_ENVIRONMENT));
        s->av = clock;
        s->traceStream = readyStreamTrace();
        s->counterLease = [[NSData alloc] initWithBytesNoCopy:s->counters length:sizeof(*s->counters)
            deallocator:^(void *address, NSUInteger length) {
                (void)length;
                readyAVClockUnmap(clock);
                ready_telemetry_writer_close(address);
            }];
    }
    s->device = d;
    s->surface = surface;
    s->extent = info->imageExtent;
    s->format = info->imageFormat;
    s->policy = ready_presentation_policy();
    s->mode = effective_mode(s->policy, info->presentMode);
    s->count = ready_policy_images(s->policy, info->minImageCount);
    const VkImageFormatListCreateInfo *list = NULL;
    for (const VkBaseInStructure *chain = info->pNext; chain; chain = chain->pNext)
        if (chain->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) list = (const void *)chain;
    VkImageFormatListCreateInfo list_copy = list ? *list : (VkImageFormatListCreateInfo){0};
    list_copy.pNext = NULL;
    VkResult result = VK_SUCCESS;
    const bool encode = d->pyrowave != NULL;
    /* Copies on the transfer-only queue (DMA engine), the encode on the
     * compute-only queue (async compute); each falls back to the private
     * graphics-family queue. */
    const uint32_t copy_family = d->transfer_queue ? d->transfer_family : d->queue_family;
    const uint32_t encode_family = d->compute_queue ? d->compute_family : d->queue_family;
    s->copy_queue = d->transfer_queue ? d->transfer_queue : d->queue;
    s->copy_lock = d->transfer_queue ? &d->transfer_lock : &d->queue_lock;
    s->encode_queue = d->compute_queue ? d->compute_queue : d->queue;
    s->encode_lock = encode_queue_mutex(d);
    if (encode) result = create_stream_commands(s, encode_family, &s->encode_pool, s->encode_commands);
    /* The images are read on those other families: concurrent sharing among
     * the game's families (or the graphics family) and ours. */
    uint32_t sharing[8];
    uint32_t sharing_count = 0;
    if (info->imageSharingMode == VK_SHARING_MODE_CONCURRENT)
        for (uint32_t f = 0; f < info->queueFamilyIndexCount && sharing_count < 6; ++f) sharing[sharing_count++] = info->pQueueFamilyIndices[f];
    else sharing[sharing_count++] = d->queue_family;
    const uint32_t ours[2] = {copy_family, encode ? encode_family : copy_family};
    for (int k = 0; k < 2; ++k) {
        bool present = false;
        for (uint32_t f = 0; f < sharing_count; ++f) present |= sharing[f] == ours[k];
        if (!present) sharing[sharing_count++] = ours[k];
    }
    const bool concurrent = sharing_count > 1;
    for (uint32_t i = 0; result == VK_SUCCESS && i < s->count; ++i) {
        const VkImageCreateInfo image_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = list ? &list_copy : NULL,
            /* PyroWave samples an sRGB image through a UNORM view. */
            .flags = ((info->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) ||
                      (encode && info->imageFormat == VK_FORMAT_B8G8R8A8_SRGB)) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
            .imageType = VK_IMAGE_TYPE_2D, .format = info->imageFormat,
            .extent = {s->extent.width, s->extent.height, 1}, .mipLevels = 1,
            .arrayLayers = info->imageArrayLayers ? info->imageArrayLayers : 1, .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = info->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | (encode ? VK_IMAGE_USAGE_SAMPLED_BIT : 0),
            .sharingMode = concurrent ? VK_SHARING_MODE_CONCURRENT : info->imageSharingMode,
            .queueFamilyIndexCount = concurrent ? sharing_count : info->queueFamilyIndexCount,
            .pQueueFamilyIndices = concurrent ? sharing : info->pQueueFamilyIndices, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        result = d->CreateImage(d->device, &image_info, NULL, &s->images[i]);
        VkMemoryRequirements requirements = {0};
        if (result == VK_SUCCESS) d->GetImageMemoryRequirements(d->device, s->images[i], &requirements);
        uint32_t type = memory_type(d, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        if (result == VK_SUCCESS && type == UINT32_MAX) result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                         .allocationSize = requirements.size, .memoryTypeIndex = type};
        if (result == VK_SUCCESS) result = d->AllocateMemory(d->device, &allocate, NULL, &s->image_memory[i]);
        if (result == VK_SUCCESS) result = d->BindImageMemory(d->device, s->images[i], s->image_memory[i], 0);

        const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                                              .flags = VK_FENCE_CREATE_SIGNALED_BIT};
        if (result == VK_SUCCESS) result = d->CreateFence(d->device, &fence_info, NULL, &s->fences[i]);
    }
    if (result != VK_SUCCESS) { free_swapchain(s); return result; }
    const char *sync = getenv("READY_PRESENT_SYNC");
    s->async = s->policy.async_mode == READY_ASYNC_AUTO ? !(sync && sync[0] == '1')
                                                       : s->policy.async_mode == READY_ASYNC_ON;
    bool mailbox = s->mode == VK_PRESENT_MODE_MAILBOX_KHR;
    if (!s->policy.mode) {
        for (const VkBaseInStructure *chain = info->pNext; chain; chain = chain->pNext) {
            if (chain->sType != VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR) continue;
            const VkSwapchainPresentModesCreateInfoKHR *modes = (const void *)chain;
            for (uint32_t n = 0; modes->pPresentModes && n < modes->presentModeCount; ++n)
                if (effective_mode(s->policy, modes->pPresentModes[n]) == VK_PRESENT_MODE_MAILBOX_KHR) mailbox = true;
        }
    }
    if (mailbox && s->async) {
        /* Binary semaphores bridge the guest waits and the private queue.
         * No command that reads the game image is recorded before selection. */
        const VkSemaphoreCreateInfo sem = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        PFN_vkCreateSemaphore create = (PFN_vkCreateSemaphore)d->GetDeviceProcAddr(device, "vkCreateSemaphore");
        s->DestroySemaphore = (PFN_vkDestroySemaphore)d->GetDeviceProcAddr(device, "vkDestroySemaphore");
        if (!create || !s->DestroySemaphore) result = VK_ERROR_INITIALIZATION_FAILED;
        for (uint32_t i = 0; result == VK_SUCCESS && i < s->count; ++i)
            result = create(device, &sem, NULL, &s->mailbox_wait[i]);
        if (result != VK_SUCCESS) { free_swapchain(s); return result; }
    }
    if (!s->async && s->mode == VK_PRESENT_MODE_MAILBOX_KHR) {
        fprintf(stderr, "READY_PRESENT policy arm fallback=fifo reason=sync\n");
        s->mode = VK_PRESENT_MODE_FIFO_KHR;
    }
    const bool vsync = s->mode != VK_PRESENT_MODE_IMMEDIATE_KHR;
    CAMetalLayer *layer = surface->layer;
    /* PyroWave encodes the game's own size; the layer scales it to the
     * window's pixels. Encoding at the window's Retina size quadruples the
     * encoder's work (on the GPU the game runs on) for no added detail:
     * Vega 64, Wild Life Extreme, 63.9 -> 66.4 fps. READY_PYROWAVE_OUTPUT=window
     * restores encoding at the displayed size. Bitrate: what Ready asks for
     * (ReadyTelemetry, live), else READY_PYROWAVE_MBPS, else the resolution preset, spread
     * over the screen's refresh. */
    double refresh = 60;
    s->output = s->extent;
    {
        /* The screen's refresh: the presentation timing the application sees. */
        VkExtent2D ignored = s->extent;
        displayed_size(layer, s->extent, &ignored, &refresh);
        s->refresh_ns = refresh > 0 ? (uint64_t)(1e9 / refresh) : UINT64_C(16666667);
        s->created_ns = now_ns();
        for (uint32_t k = 0; k < MAX_IMAGES; ++k) s->image_timing[k] = -1;
    }
    if (encode) {
        VkExtent2D displayed = s->extent;
        displayed_size(layer, s->extent, &displayed, &refresh);
        const char *output_env = getenv("READY_PYROWAVE_OUTPUT");
        if (output_env && !strcmp(output_env, "window")) s->output = displayed;
        s->refresh_hz = refresh > 0 ? refresh : 60;
        stream_set_rate(s, stream_requested(s->counters, s->output));
        stream_timer_setup(s, encode_family);
    }
    const CGSize size = encode ? CGSizeMake(s->output.width, s->output.height) : CGSizeMake(s->extent.width, s->extent.height);
    void (^configure)(void) = ^{ layer.drawableSize = size; layer.displaySyncEnabled = vsync; };
    if (NSThread.isMainThread) configure(); else dispatch_sync(dispatch_get_main_queue(), configure);
    if (info->oldSwapchain) { /* the application destroys it; nothing is shared */ }
    if (encode) {
        const ReadyPyroWaveNative native = {
            .gipa = pyrowave_gipa, .instance = d->instance, .physical = d->physical, .device = d->device,
            .features = d->pyrowave, .queues = d->queue_infos, .queue_count = d->queue_info_count,
            .device_extensions = (const char *const *)d->extensions, .device_extension_count = d->extension_count,
            .queue = s->encode_queue, .queue_family = encode_family,
            .queue_index = d->compute_queue ? d->compute_index : d->queue_index,
            .queue_type = d->compute_queue ? VK_QUEUE_COMPUTE_BIT : VK_QUEUE_GRAPHICS_BIT,
            .graphics_queue = d->queue, .graphics_family = d->queue_family,
            .lock = codec_queues_lock, .unlock = codec_queues_unlock, .lock_context = d,
            .metal_device = (__bridge void *)surface->layer.device};
        s->codec = ready_pyrowave_create(&native);
        s->codec_failed = s->codec == NULL;
    }
    if (!s->codec && (result = ensure_framebuffer_copy(s)) != VK_SUCCESS) {
        free_swapchain(s);
        return result;
    }
    s->flow.depth = s->async ? ready_arm_depth(s->policy, s->count) : 1;
    if (s->async) {
        s->flow.permits = (void *)CFBridgingRetain(dispatch_semaphore_create(s->flow.depth));
        dispatch_queue_attr_t attributes =
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        s->worker = (void *)CFBridgingRetain(dispatch_queue_create("app.ready.present", attributes));
        s->codec_free = (void *)CFBridgingRetain(dispatch_semaphore_create(1));
        for (uint32_t i = 0; i < s->count; ++i)
            s->image_free[i] = (void *)CFBridgingRetain(dispatch_semaphore_create(1));
    }
    fprintf(stderr, "READY_PRESENT policy arm output=mac requested=%s images=%u mode=%d flight=%u async=%d\n",
            ready_policy_mode_name(s->policy.mode), s->count, s->mode, s->flow.depth, s->async);
    fprintf(stderr, "READY_PRESENT swapchain=%p %ux%u images=%u format=%d mode=%d transport=%s present=%s "
            "output=%ux%u refresh=%.0f budget=%zu copy_queue=%s encode_queue=%s sharing=%u\n",
            (void *)s, s->extent.width, s->extent.height, s->count, s->format, s->mode,
            s->codec ? "pyrowave" : "framebuffer", s->async ? "async" : "sync", s->output.width, s->output.height,
            refresh, s->budget, d->transfer_queue ? "transfer" : "graphics", d->compute_queue ? "compute" : "graphics",
            concurrent ? sharing_count : 1);
    if (!encode) s->refresh_hz = refresh > 0 ? refresh : 60;
    stream_publish(s);
    *output = (VkSwapchainKHR)(uintptr_t)s;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL destroy_swapchain(VkDevice device, VkSwapchainKHR handle,
                                                    const VkAllocationCallbacks *allocator)
{
    ready_swapchain *s = swapchain_from(handle);
    if (s) {
        if (s->display) atomic_compare_exchange_strong(&dtrace_swapchain, &(ready_swapchain *){s}, NULL);
        if (s->display) fprintf(stderr, "READY_PRESENT destroy_swapchain bridged begin\n");
        const bool display = s->display;
        free_swapchain(s);
        if (display) fprintf(stderr, "READY_PRESENT destroy_swapchain bridged done\n");
        return;
    }
    device_record *d = find_device(device);
    direct_reflex_destroy(handle);
    remove_native_present_layers(d, handle);
    driver_frame_forget(handle);
    PFN_vkDestroySwapchainKHR native = d ? (PFN_vkDestroySwapchainKHR)d->GetDeviceProcAddr(device, "vkDestroySwapchainKHR") : NULL;
    if (native && handle) native(device, handle, allocator);
}

static VKAPI_ATTR VkResult VKAPI_CALL swapchain_images(VkDevice device, VkSwapchainKHR handle, uint32_t *count,
                                                       VkImage *images)
{
    ready_swapchain *s = swapchain_from(handle);
    if (!s) {
        device_record *d = find_device(device);
        PFN_vkGetSwapchainImagesKHR native = d ? (PFN_vkGetSwapchainImagesKHR)d->GetDeviceProcAddr(device, "vkGetSwapchainImagesKHR") : NULL;
        return native ? native(device, handle, count, images) : VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!images) { *count = s->count; return VK_SUCCESS; }
    uint32_t copy = *count < s->count ? *count : s->count;
    memcpy(images, s->images, copy * sizeof(*images));
    *count = copy;
    return copy < s->count ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult signal_acquire(device_record *d, VkSemaphore semaphore, VkFence fence)
{
    if (!semaphore && !fence) return VK_SUCCESS;
    /* A real (empty) command buffer: the signal then travels through the GPU
     * like other work instead of a driver-side path for empty submissions. */
    if (!d->signal_commands && !getenv("READY_PRESENT_EMPTY_SUBMIT")) {
        const VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                                   .queueFamilyIndex = d->queue_family};
        const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT};
        if (d->CreateCommandPool(d->device, &pool_info, NULL, &d->signal_pool) == VK_SUCCESS) {
            const VkCommandBufferAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                      .commandPool = d->signal_pool,
                                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                                      .commandBufferCount = 1};
            if (d->AllocateCommandBuffers(d->device, &info, &d->signal_commands) != VK_SUCCESS ||
                d->BeginCommandBuffer(d->signal_commands, &begin) != VK_SUCCESS ||
                d->EndCommandBuffer(d->signal_commands) != VK_SUCCESS)
                d->signal_commands = VK_NULL_HANDLE;
        }
    }
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                 .commandBufferCount = d->signal_commands ? 1 : 0,
                                 .pCommandBuffers = &d->signal_commands,
                                 .signalSemaphoreCount = semaphore ? 1 : 0, .pSignalSemaphores = &semaphore};
    pthread_mutex_lock(&d->queue_lock);
    VkResult result = d->QueueSubmit(d->queue, 1, &submit, fence);
    pthread_mutex_unlock(&d->queue_lock);
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL acquire_image(VkDevice device, VkSwapchainKHR handle, uint64_t timeout,
                                                    VkSemaphore semaphore, VkFence fence, uint32_t *index)
{
    ready_swapchain *s = swapchain_from(handle);
    if (!s) {
        device_record *d = find_device(device);
        PFN_vkAcquireNextImageKHR native = d ? (PFN_vkAcquireNextImageKHR)d->GetDeviceProcAddr(device, "vkAcquireNextImageKHR") : NULL;
        return native ? native(device, handle, timeout, semaphore, fence, index) : VK_ERROR_SURFACE_LOST_KHR;
    }
    if (!index) return VK_ERROR_SURFACE_LOST_KHR;
    if (s->port) return acquire_port(s, timeout, semaphore, fence, index);
    const uint32_t chosen = s->next_index;
    const uint64_t acquire_started = now_ns();
    if (present_trace())
        fprintf(stderr, "READY_PTRACE acquire swapchain=%p chosen=%u timeout=%llu semaphore=%p fence=%p\n", (void *)s, chosen,
                (unsigned long long)timeout, (void *)semaphore, (void *)fence);
    if (s->mailbox_wait[chosen]) {
        /* The Vulkan copy fence may still belong to the previous use while
         * a mailbox job waits for selection. Wait for its own retirement. */
        dispatch_semaphore_t available = (__bridge dispatch_semaphore_t)s->image_free[chosen];
        dispatch_time_t deadline = timeout == UINT64_MAX ? DISPATCH_TIME_FOREVER :
            dispatch_time(DISPATCH_TIME_NOW, timeout > INT64_MAX ? INT64_MAX : (int64_t)timeout);
        if (dispatch_semaphore_wait(available, deadline)) return timeout ? VK_TIMEOUT : VK_NOT_READY;
        dispatch_semaphore_signal(available);
        const int failed = atomic_load(&s->sticky_error);
        if (failed != VK_SUCCESS) return (VkResult)failed;
        if (timeout != UINT64_MAX) {
            const uint64_t elapsed = now_ns() - acquire_started;
            timeout = elapsed < timeout ? timeout - elapsed : 0;
        }
    }
    /* The image is free once its previous copy has completed. */
    if (dtrace_enabled() && s->display)
        fprintf(stderr, "READY_DTRACE tid=%llu acquire begin chosen=%u timeout=%llu\n", (unsigned long long)dtrace_tid(), chosen, (unsigned long long)timeout);
    VkResult result = s->device->WaitForFences(s->device->device, 1, &s->fences[chosen], VK_TRUE, timeout);
    if (dtrace_enabled() && s->display)
        fprintf(stderr, "READY_DTRACE tid=%llu acquire fence=%d\n", (unsigned long long)dtrace_tid(), result);
    if (result == VK_SUCCESS) result = signal_acquire(s->device, semaphore, fence);
    if (result != VK_SUCCESS) {
        static _Atomic uint32_t reported;
        if (atomic_fetch_add(&reported, 1) < 40)
            fprintf(stderr, "READY_PRESENT layer acquire result=%d swapchain=%p chosen=%u timeout=%llu display=%d\n", result, (void *)s,
                    chosen, (unsigned long long)timeout, s->display);
        return result;
    }
    s->next_index = (chosen + 1) % s->count;
    s->acquire_begin[chosen] = acquire_started;
    s->acquire_end[chosen] = now_ns();
    s->acquire_tid[chosen] = dtrace_tid();
    *index = chosen;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL acquire_image2(VkDevice device, const VkAcquireNextImageInfoKHR *info,
                                                     uint32_t *index)
{
    return acquire_image(device, info->swapchain, info->timeout, info->semaphore, info->fence, index);
}


/* ------------------------------------------------------------- latency
 * Swapchains the layer presents itself get Reflex (VK_NV_low_latency2) here:
 * the driver never sees their presents, so its own sleep cannot work.
 *
 * Per frame (the application's present id), host times on CLOCK_UPTIME_RAW:
 * the application's markers (simulation start, input sample, render submit,
 * present), the layer's present call, the end of the game's GPU work and of
 * the encode (GPU timestamps of the encode command buffer, which starts once
 * the game's semaphores signal, converted with calibrated timestamps), when
 * the frame was handed to Metal and when macOS put it on screen.
 *
 * The sleep (vkLatencySleepNV): with low latency mode on, the next frame's
 * simulation starts when the GPU is predicted to finish the frames already
 * queued, minus the CPU time the game takes from simulation start to its
 * first render submit, minus a margin. The prediction walks from the last
 * finished frame: each queued frame starts at the later of the previous
 * frame's end and its own first submit, and takes W, the measured GPU time
 * after a frame could start. W is measured from that same rule, so a frame
 * delayed by the sleep does not inflate it.
 * READY_REFLEX=0: only the application's minimum interval (old behaviour).
 * READY_REFLEX_MARGIN_US (default 5000): queue kept for the GPU. Cyberpunk 4K DLSS Quality on the
 * RTX 3090 (2026-12-10), simulation to screen / fps: old sleep 122.9 ms / 38.5; margin 1 ms 55.6 /
 * 35.1 (the GPU starved while the game submitted); 5 ms 58.2 / 38.0, 1 % low 21.2 -> 26.1.
 * READY_LATENCY=<seconds>: READY_LATENCY lines with medians per interval. */
#define LAT_RING 64u
enum { LM_SIM_START = 0, LM_SIM_END = 1, LM_RS_START = 2, LM_RS_END = 3, LM_PRESENT_START = 4, LM_PRESENT_END = 5,
       LM_INPUT = 6, LM_COUNT = 7 };
typedef struct {
    uint64_t id;
    uint64_t marker[LM_COUNT];
    uint64_t sleep_begin, sleep_end, present, game_end, encode_end, shown, presented;
    uint64_t acquire0, acquire1, acquire_tid, present_tid, marker_tid[LM_COUNT];
    uint64_t gpu_start;                 /* the frame's first graphics submission began on the GPU (adaptive) */
    uint64_t al_index;                  /* AMD Anti-Lag: the application's frameIndex, if it gave one */
    double gpu_starved_ns, first_queue_ns;
    bool reported;
} lat_frame;
#define LAT_STATS 512u
typedef struct latency_state {
    uint64_t created;                   /* READY_LATENCY_FRAMES window base */
    pthread_mutex_t lock;
    pthread_cond_t cond;
    lat_frame f[LAT_RING];
    uint64_t presented_id;              /* highest id the application presented */
    uint64_t max_marker_id;             /* highest id seen in a marker */
    uint64_t done_id, done_end;         /* last frame whose game work ended, and when */
    uint64_t pending_sleep_begin, pending_sleep_end;
    uint64_t last_wake_ns;             /* owned by the serial latency worker */
    ReadyFrameWait frame_wait;          /* only accessed under lock */
    _Atomic int signal_error;
    double work_ns, work_dev, cpu_ns, cpu_dev;    /* W and C estimates */
    uint32_t work_samples, cpu_samples;
    /* device -> host clock */
    PFN_vkGetCalibratedTimestampsKHR calibrate;
    bool calibrate_looked;
    uint64_t cal_host, cal_device, cal_at;
    /* statistics */
    uint64_t window_start;
    uint32_t n;
    float st[16][LAT_STATS];
    uint64_t sleeps, sleep_ns_total, markers_seen;
    /* Adaptive margin (reflex_frame_metrics). */
    double margin_ns;
    float starve_hist[8];
    unsigned hist_n, hist_i, hold, hold_base, since_step, quiet_steps, margin_logs;
    uint64_t rj_seen, gfx_end;
    /* Finished submissions not judged yet (host ns: submit end, start, end; queue), oldest kept
     * until no earlier-starting job can still be running. */
    uint64_t pending[1024][4];
    unsigned pending_n;
    /* AMD Anti-Lag (anti_lag_update): frames numbered by the application's input stage calls. */
    bool al_used, al_on, al_auto_margin;
    uint64_t al_next_id, al_last_wake, al_resyncs;
    /* Driver-level low latency (ll_frame): frames begun by the layer's own pacing. */
    bool ll_used;
    uint64_t app_sleep_at;              /* last vkLatencySleepNV from the application */
    uint32_t ll_presents_since_wait;
    int ll_path;                        /* last path reported (READY_LOWLATENCY lines) */
    /* Queue servo (pace_feedback): frames without the game's own render-submit marker. */
    int pace_kind;                      /* 0 none, 1 lead before the GPU is free (Anti-Lag call), 2 hold at the release */
    double pace_margin_ns;              /* queue wanted in front of the GPU; < 0: one GPU frame */
    double pace_lead_ns, pace_hold_ns;
    uint64_t pace_frames, pace_starved;
    double pace_slack_sum;
} latency_state;
static void reflex_frame_metrics(ready_swapchain *s, latency_state *l, lat_frame *f);

static bool reflex_adaptive(void);
static double reflex_margin_ns(void)
{
    static double margin = -1;
    if (margin < 0) {
        const char *env = getenv("READY_REFLEX_MARGIN_US");
        margin = env ? atof(env) * 1000.0 : 5000000.0;
        if (margin < 0) margin = 0;
    }
    return margin;
}
static bool reflex_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *env = getenv("READY_REFLEX"); on = !(env && !strcmp(env, "0")); }
    return on;
}
/* AMD Anti-Lag's queue kept for the GPU, same rule as Reflex's: READY_ANTI_LAG_MARGIN_US, default 5000. */
static double anti_lag_margin_ns(void)
{
    static double margin = -1;
    if (margin < 0) {
        const char *env = getenv("READY_ANTI_LAG_MARGIN_US");
        margin = env ? atof(env) * 1000.0 : 5000000.0;
        if (margin < 0) margin = 0;
    }
    return margin;
}
/* READY_LOW_LATENCY: low latency for every game, as the Windows drivers' setting (NVIDIA Low
 * Latency Mode, AMD Anti-Lag): 0/unset off, "on" (1) at most one frame queued for the GPU,
 * "ultra" (2) frames begun just in time for the GPU (see ll_frame). */
static int low_latency_setting(void)
{
    static int setting = -1;
    if (setting < 0) {
        const char *env = getenv("READY_LOW_LATENCY");
        setting = !env || !*env ? 0 : !strcmp(env, "ultra") || env[0] == '2' ? 2 : !strcmp(env, "on") || env[0] == '1' ? 1 : 0;
    }
    return setting;
}
/* Ultra's queue kept for the GPU: READY_LOW_LATENCY_MARGIN_US, default 5000 (as Reflex). */
static double low_latency_margin_ns(void)
{
    static double margin = -1;
    if (margin < 0) {
        const char *env = getenv("READY_LOW_LATENCY_MARGIN_US");
        margin = env ? atof(env) * 1000.0 : 5000000.0;
        if (margin < 0) margin = 0;
    }
    return margin;
}
static double latency_report_s(void)
{
    static double interval = -1;
    if (interval < 0) { const char *env = getenv("READY_LATENCY"); interval = env ? atof(env) : 0; }
    return interval;
}

static latency_state *lat_get(ready_swapchain *s)
{
    latency_state *l = atomic_load(&s->lat);
    if (l) return l;
    latency_state *fresh = calloc(1, sizeof(*fresh));
    if (!fresh) return NULL;
    fresh->created = now_ns();
    fresh->margin_ns = reflex_margin_ns();
    fresh->al_auto_margin = !low_latency_setting() && !getenv("READY_ANTI_LAG_MARGIN_US");
    fresh->hold_base = 60;
    pthread_mutex_init(&fresh->lock, NULL);
    pthread_cond_init(&fresh->cond, NULL);
    latency_state *expected = NULL;
    if (!atomic_compare_exchange_strong(&s->lat, &expected, fresh)) { free(fresh); return expected; }
    return fresh;
}
/* The record of frame id (reset when the slot held another frame); lock held. */
static lat_frame *lat_frame_for(latency_state *l, uint64_t id)
{
    lat_frame *f = &l->f[id % LAT_RING];
    if (f->id != id) { memset(f, 0, sizeof(*f)); f->id = id; }
    return f;
}
static lat_frame *lat_frame_if(latency_state *l, uint64_t id)
{
    lat_frame *f = &l->f[id % LAT_RING];
    return id && f->id == id ? f : NULL;
}

static void lat_marker_state(latency_state *l, uint64_t id, uint32_t marker);
static void lat_marker(ready_swapchain *s, uint64_t id, uint32_t marker)
{
    if (marker >= LM_COUNT || !id) return;
    latency_state *l = lat_get(s);
    if (l) lat_marker_state(l, id, marker);
}
static void lat_marker_state(latency_state *l, uint64_t id, uint32_t marker)
{
    if (marker >= LM_COUNT || !id) return;
    const uint64_t now = now_ns();
    pthread_mutex_lock(&l->lock);
    lat_frame *f = lat_frame_for(l, id);
    if (!f->marker[marker]) { f->marker[marker] = now; f->marker_tid[marker] = dtrace_tid(); }
    if (id > l->max_marker_id) l->max_marker_id = id;
    static atomic_bool said;
    if (!atomic_exchange(&said, true)) fprintf(stderr, "READY_LATENCY first marker id=%llu kind=%u\n", (unsigned long long)id, marker);
    if (marker == LM_SIM_START && !f->sleep_end && l->pending_sleep_end) {
        f->sleep_begin = l->pending_sleep_begin;
        f->sleep_end = l->pending_sleep_end;
        l->pending_sleep_begin = l->pending_sleep_end = 0;
    }
    ++l->markers_seen;
    pthread_mutex_unlock(&l->lock);
}

/* The application presents a frame: id is its present id (VK_KHR_present_id), or 0 when it gives
 * none; then the frame is the oldest one whose present marker came and that has no present yet
 * (the application's present follows its PRESENT_START marker). Returns the frame's id or 0. */
static uint64_t lat_present(ready_swapchain *s, uint64_t id, uint64_t when, uint32_t image)
{
    latency_state *l = lat_get(s);
    if (!l) return 0;
    const uint64_t raw = id;
    pthread_mutex_lock(&l->lock);
    if (l->al_used) id = 0; /* Anti-Lag frames are numbered by the input stage calls, not by present ids */
    if (!id && l->max_marker_id) {
        const uint64_t low = l->max_marker_id >= LAT_RING ? l->max_marker_id - LAT_RING + 1 : 1;
        for (uint64_t c = (l->presented_id + 1 > low ? l->presented_id + 1 : low); c <= l->max_marker_id; ++c) {
            const lat_frame *f = lat_frame_if(l, c);
            if (f && !f->present && (f->marker[LM_PRESENT_START] || f->marker[LM_PRESENT_END])) { id = c; break; }
        }
    }
    if (!id && l->al_used && l->max_marker_id) {
        /* AMD Anti-Lag without presentation info (vkd3d-proton): frames are numbered by the
         * application's input stage calls, one per frame, so a present is the oldest input frame
         * not presented yet. A backlog beyond 6 frames means inputs without presents of their own
         * (orphans): resynchronize on the newest two. */
        uint64_t c = l->presented_id + 1;
        const uint64_t low = l->max_marker_id >= LAT_RING ? l->max_marker_id - LAT_RING + 1 : 1;
        if (c < low) c = low;
        if (l->max_marker_id >= c + 6) { c = l->max_marker_id - 1; ++l->al_resyncs; }
        for (; c <= l->max_marker_id; ++c) {
            const lat_frame *f = lat_frame_if(l, c);
            if (f && !f->present && f->marker[LM_SIM_START]) { id = c; break; }
        }
    }
    if (!id && l->ll_used && !l->al_used && l->max_marker_id) {
        /* Low latency pacing without present ids: frames are numbered by the pacing itself. */
        const uint64_t low = l->max_marker_id >= LAT_RING ? l->max_marker_id - LAT_RING + 1 : 1;
        for (uint64_t c = (l->presented_id + 1 > low ? l->presented_id + 1 : low); c <= l->max_marker_id; ++c) {
            const lat_frame *f = lat_frame_if(l, c);
            if (f && !f->present && f->marker[LM_SIM_START]) { id = c; break; }
        }
    }
    if (id) {
        lat_frame *f = lat_frame_for(l, id);
        f->present = when;
        f->present_tid = dtrace_tid();
        if (image < MAX_IMAGES) {
            f->acquire0 = s->acquire_begin[image];
            f->acquire1 = s->acquire_end[image];
            f->acquire_tid = s->acquire_tid[image];
        }
        if (id > l->presented_id) l->presented_id = id;
        /* Recheck the input deadline as soon as the presentation time is known. */
        if (l->pace_kind == 1 && id > l->done_id && !f->marker[LM_RS_START])
            pthread_cond_broadcast(&l->cond);
    }
    pthread_mutex_unlock(&l->lock);
    static atomic_uint said;
    if (atomic_fetch_add(&said, 1) < 3)
        fprintf(stderr, "READY_LATENCY present raw_id=%llu frame=%llu\n", (unsigned long long)raw, (unsigned long long)id);
    return id;
}

/* Host time of a device timestamp, from a calibration at most a second old; 0 if unknown. Lock held. */
static uint64_t lat_device_to_host(ready_swapchain *s, latency_state *l, uint64_t ticks)
{
    device_record *d = s->device;
    const uint64_t now = now_ns();
    if (!l->calibrate_looked) {
        l->calibrate_looked = true;
        l->calibrate = (PFN_vkGetCalibratedTimestampsKHR)d->GetDeviceProcAddr(d->device, "vkGetCalibratedTimestampsKHR");
        if (!l->calibrate) l->calibrate = (PFN_vkGetCalibratedTimestampsKHR)d->GetDeviceProcAddr(d->device, "vkGetCalibratedTimestampsEXT");
    }
    if (l->calibrate && (!l->cal_at || now - l->cal_at > UINT64_C(1000000000))) {
        const VkCalibratedTimestampInfoKHR domain = {.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,
                                                     .timeDomain = VK_TIME_DOMAIN_DEVICE_KHR};
        uint64_t device = 0, deviation = 0;
        const uint64_t before = now_ns();
        if (l->calibrate(d->device, 1, &domain, &device, &deviation) == VK_SUCCESS) {
            const uint64_t after = now_ns();
            l->cal_host = before + (after - before) / 2;
            l->cal_device = device;
            l->cal_at = after;
        }
    }
    if (!l->cal_at || s->timestamp_period <= 0) return 0;
    const int64_t delta = (int64_t)((ticks - l->cal_device) & s->timestamp_mask);
    const int64_t signed_delta = (s->timestamp_mask != UINT64_MAX && (uint64_t)delta > s->timestamp_mask / 2)
                                     ? delta - (int64_t)s->timestamp_mask - 1 : delta;
    return (uint64_t)((int64_t)l->cal_host + (int64_t)((double)signed_delta * s->timestamp_period));
}

static int lat_cmp(const void *a, const void *b)
{
    const float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}
static void lat_stats_print(latency_state *l)
{
    static const char *names[16] = {"sleep", "sim_to_submit", "submit_to_present", "present_to_gpu_end", "encode",
                                    "encode_to_metal", "metal_to_screen", "sim_to_screen", "input_to_screen", "sim_duration",
                                    "submit_span", "submit_end_to_game_present", "game_present_to_layer", "gpu_starved",
                                    "first_job_queue", "sim_to_gpu_end"};
    char text[1600];
    int used = snprintf(text, sizeof(text), "READY_LATENCY frames=%u reflex=%d adaptive=%d margin=%.2f W=%.2f C=%.2f samples=%u/%u markers=%llu",
                        l->n, reflex_enabled(), reflex_adaptive(), (reflex_adaptive() ? l->margin_ns : reflex_margin_ns()) / 1e6,
                        l->work_ns / 1e6, (l->cpu_ns + 2 * l->cpu_dev) / 1e6, l->work_samples,
                        l->cpu_samples, (unsigned long long)l->markers_seen);
    if (l->al_used)
        used += snprintf(text + used, sizeof(text) - used, " antilag=%d antilag_margin=%.2f resyncs=%llu", l->al_on,
                         anti_lag_margin_ns() / 1e6, (unsigned long long)l->al_resyncs);
    if (l->pace_kind) {
        /* The legacy starved counter measures Present after the previous GPU end,
         * not hardware idle time. */
        used += snprintf(text + used, sizeof(text) - used, " pace=%s %.1f ms margin=%.1f queue_wait=%.1f starved=%.0f%%",
                         l->pace_kind == 1 ? "lead" : "hold", (l->pace_kind == 1 ? l->pace_lead_ns : l->pace_hold_ns) / 1e6,
                         (l->pace_margin_ns >= 0 ? l->pace_margin_ns : l->work_ns) / 1e6,
                         l->pace_frames ? l->pace_slack_sum / (double)l->pace_frames / 1e6 : 0.0,
                         l->pace_frames ? 100.0 * (double)l->pace_starved / (double)l->pace_frames : 0.0);
        l->pace_frames = l->pace_starved = 0;
        l->pace_slack_sum = 0;
    }
    for (int k = 0; k < 16 && used < (int)sizeof(text) - 48; ++k) {
        float v[LAT_STATS];
        uint32_t m = 0;
        for (uint32_t j = 0; j < l->n; ++j) if (l->st[k][j] >= 0) v[m++] = l->st[k][j];
        if (!m) continue;
        qsort(v, m, sizeof(float), lat_cmp);
        used += snprintf(text + used, sizeof(text) - used, " %s=%.1f/%.1f", names[k], v[m / 2], v[(m * 9) / 10]);
    }
    fprintf(stderr, "%s (ms median/p90)\n", text);
    l->n = 0;
}
/* A frame is complete (on screen or dropped): its numbers go to the statistics. Lock held. */
/* READY_LATENCY_FRAMES=<start_s>:<seconds> (from the first latency use): one READY_LATF line per
 * frame whose simulation started in the window, every time in host microseconds (CLOCK_UPTIME_RAW,
 * like READY_GT_JOB), with the threads of the markers, the acquire and the present. Lock held. */
static void lat_frame_dump(latency_state *l, const lat_frame *f)
{
    static double from = -1, to;
    if (from < 0) {
        const char *spec = getenv("READY_LATENCY_FRAMES");
        double a = 0, b = 0;
        if (spec && sscanf(spec, "%lf:%lf", &a, &b) == 2 && b > 0) { from = a; to = a + b; } else { from = 0; to = 0; }
    }
    if (to <= 0 || !f->marker[LM_SIM_START]) return;
    const double at = (double)(f->marker[LM_SIM_START] - l->created) / 1e9;
    if (at < from || at >= to) return;
#define US(x) ((unsigned long long)((x) / 1000))
    fprintf(stderr, "READY_LATF id=%llu sim0=%llu sim1=%llu rs0=%llu rs1=%llu ps0=%llu ps1=%llu acq0=%llu acq1=%llu present=%llu "
            "game_end=%llu encode_end=%llu shown=%llu screen=%llu tid_sim=%llx tid_rs0=%llx tid_rs1=%llx tid_ps=%llx tid_acq=%llx tid_present=%llx sleep0=%llu sleep1=%llu\n",
            (unsigned long long)f->id, US(f->marker[LM_SIM_START]), US(f->marker[LM_SIM_END]), US(f->marker[LM_RS_START]),
            US(f->marker[LM_RS_END]), US(f->marker[LM_PRESENT_START]), US(f->marker[LM_PRESENT_END]), US(f->acquire0), US(f->acquire1),
            US(f->present), US(f->game_end), US(f->encode_end), US(f->shown), US(f->presented),
            (unsigned long long)f->marker_tid[LM_SIM_START], (unsigned long long)f->marker_tid[LM_RS_START],
            (unsigned long long)f->marker_tid[LM_RS_END], (unsigned long long)f->marker_tid[LM_PRESENT_START],
            (unsigned long long)f->acquire_tid, (unsigned long long)f->present_tid,
            US(f->sleep_begin), US(f->sleep_end));
#undef US
}

static void lat_account(latency_state *l, lat_frame *f)
{
    if (!f->reported && f->presented) lat_frame_dump(l, f);
    if (f->reported || !f->presented || latency_report_s() <= 0) return;
    f->reported = true;
    const uint64_t now = now_ns();
    if (!l->window_start) l->window_start = now;
    if (l->n < LAT_STATS) {
        const uint64_t sim = f->marker[LM_SIM_START], rs = f->marker[LM_RS_START] ? f->marker[LM_RS_START] : f->marker[LM_RS_END];
#define LAT_D(a, b) ((a) && (b) && (b) >= (a) ? (float)((double)((b) - (a)) / 1e6) : -1.0f)
        const uint32_t j = l->n++;
        l->st[0][j] = LAT_D(f->sleep_begin, f->sleep_end);
        l->st[1][j] = LAT_D(sim, rs);
        l->st[2][j] = LAT_D(rs, f->present);
        l->st[3][j] = LAT_D(f->present, f->game_end);
        l->st[4][j] = LAT_D(f->game_end, f->encode_end);
        l->st[5][j] = LAT_D(f->encode_end, f->shown);
        l->st[6][j] = LAT_D(f->shown, f->presented);
        l->st[7][j] = LAT_D(sim, f->presented);
        l->st[8][j] = LAT_D(f->marker[LM_INPUT], f->presented);
        /* The render thread's share (submit_to_present) split by the game's own markers: simulation,
         * first to last render submit, last submit to the game's Present, Present to the layer
         * (vkd3d-proton's presentation thread). */
        l->st[9][j] = LAT_D(sim, f->marker[LM_SIM_END]);
        l->st[10][j] = LAT_D(f->marker[LM_RS_START], f->marker[LM_RS_END]);
        l->st[11][j] = LAT_D(f->marker[LM_RS_END], f->marker[LM_PRESENT_START]);
        l->st[12][j] = LAT_D(f->marker[LM_PRESENT_START], f->present);
        l->st[13][j] = f->gpu_start ? (float)(f->gpu_starved_ns / 1e6) : -1.0f;
        l->st[14][j] = f->gpu_start ? (float)(f->first_queue_ns / 1e6) : -1.0f;
        l->st[15][j] = LAT_D(sim, f->game_end);
#undef LAT_D
    }
    if ((double)(now - l->window_start) >= latency_report_s() * 1e9) {
        lat_stats_print(l);
        l->window_start = now;
    }
}

/* A late Present does not imply GPU starvation: earlier submissions can already
 * be running. Keep that measurement for diagnostics and for the release hold,
 * but do not integrate it into the Anti-Lag input deadline. Lock held. */
static void pace_feedback(latency_state *l, const lat_frame *f, const lat_frame *prev)
{
    if (!l->pace_kind || !f->present || !prev || !prev->game_end) return;
    const double slack = (double)prev->game_end - (double)f->present;
    if (slack > 3e8 || slack < -3e8) return;
    const double margin = l->pace_margin_ns >= 0 ? l->pace_margin_ns : l->work_ns;
    const double error = slack - margin; /* > 0: the frame waited longer than wanted */
    ++l->pace_frames;
    l->pace_slack_sum += slack;
    if (slack < 0) ++l->pace_starved;
    if (l->pace_kind == 2) {
        l->pace_hold_ns += error > 0 ? 0.1 * error : 0.3 * error;
        const double cap = fmin(2 * l->work_ns, 1e8);
        if (l->pace_hold_ns > cap) l->pace_hold_ns = cap;
        if (l->pace_hold_ns < 0) l->pace_hold_ns = 0;
    }
}

/* The game's work for frame id ended at game_end and its encode at encode_end (host ns). */
static void lat_gpu_done(ready_swapchain *s, uint64_t id, uint64_t game_end, uint64_t encode_end)
{
    latency_state *l = atomic_load(&s->lat);
    if (!l || !id) return;
    pthread_mutex_lock(&l->lock);
    lat_frame *f = lat_frame_if(l, id);
    if (f) {
        f->game_end = game_end;
        f->encode_end = encode_end;
        /* W: GPU time after the frame could start (previous frame ended, first submit made). */
        const lat_frame *prev = lat_frame_if(l, id - 1);
        const uint64_t first_submit = f->marker[LM_RS_START] ? f->marker[LM_RS_START] : f->present;
        if (prev && prev->game_end && first_submit) {
            const uint64_t start = prev->game_end > first_submit ? prev->game_end : first_submit;
            if (game_end > start) {
                const double sample = (double)(game_end - start);
                if (sample < 2e8) {
                    if (l->work_samples) {
                        /* Limit the effect of an isolated long frame on the
                         * estimate of normal queue completion variation. */
                        double delta = fmin(fabs(sample - l->work_ns), l->work_ns * 0.5);
                        l->work_dev += 0.15 * (delta - l->work_dev);
                    }
                    l->work_ns = l->work_samples ? l->work_ns + 0.15 * (sample - l->work_ns) : sample;
                    ++l->work_samples;
                }
            }
        }
        /* C: CPU time from simulation start to the first render submit. */
        if (f->marker[LM_SIM_START] && first_submit > f->marker[LM_SIM_START]) {
            const double sample = (double)(first_submit - f->marker[LM_SIM_START]);
            if (sample < 2e8) {
                if (!l->cpu_samples) { l->cpu_ns = sample; l->cpu_dev = 0; }
                else {
                    l->cpu_dev += 0.15 * (fabs(sample - l->cpu_ns) - l->cpu_dev);
                    l->cpu_ns += 0.15 * (sample - l->cpu_ns);
                }
                ++l->cpu_samples;
            }
        }
        if (id > l->done_id) { l->done_id = id; l->done_end = game_end; }
        pace_feedback(l, f, prev);
        reflex_frame_metrics(s, l, f);
    }
    ready_frame_notify(&l->frame_wait);
    pthread_cond_broadcast(&l->cond);
    pthread_mutex_unlock(&l->lock);
}

static void lat_shown(ready_swapchain *s, uint64_t id, uint64_t shown)
{
    latency_state *l = atomic_load(&s->lat);
    if (!l || !id) return;
    pthread_mutex_lock(&l->lock);
    lat_frame *f = lat_frame_if(l, id);
    /* A queued drawable can reach the screen before the worker wakes. */
    if (f) { f->shown = shown; if (f->presented) lat_account(l, f); }
    pthread_mutex_unlock(&l->lock);
}
/* From Metal's presented handler: takes the state, which outlives the swapchain. */
static void lat_on_screen(latency_state *l, uint64_t id, uint64_t presented)
{
    if (!l || !id) return;
    pthread_mutex_lock(&l->lock);
    lat_frame *f = lat_frame_if(l, id);
    if (f) { f->presented = presented; if (f->shown) lat_account(l, f); }
    pthread_mutex_unlock(&l->lock);
}

/* When the GPU is predicted to finish every frame the game has begun (simulation started), 0 if
 * unknown. A game renders a frame while it simulates the next one, so frames still being recorded
 * count too: a frame without a submit yet is expected C after its simulation start. Lock held. */
static uint64_t lat_predict_free(latency_state *l, uint64_t now)
{
    if (l->work_samples < 8 || l->cpu_samples < 8 || !l->done_id) return 0;
    const double lead = l->cpu_ns + 2 * l->cpu_dev;
    uint64_t end = l->done_end;
    const uint64_t last = l->max_marker_id > l->presented_id ? l->max_marker_id : l->presented_id;
    for (uint64_t id = l->done_id + 1; id <= last; ++id) {
        const lat_frame *f = lat_frame_if(l, id);
        if (!f) continue;
        uint64_t first = f->marker[LM_RS_START] ? f->marker[LM_RS_START] : f->present;
        if (!first && f->marker[LM_SIM_START]) first = f->marker[LM_SIM_START] + (uint64_t)lead;
        if (!first) continue;
        if (first < now && !f->marker[LM_RS_START] && !f->present) first = now; /* late: assume now */
        if (first > end) end = first;
        end += (uint64_t)l->work_ns;
    }
    return end;
}

/* The predictive part of vkLatencySleepNV (and of AMD Anti-Lag's input stage, and of the layer's
 * own low latency): returns once the next frame should start. margin -1: Reflex's margin (fixed
 * or adaptive); -2: one GPU frame (a full frame stays queued). Returns whether a prediction
 * existed (false while the estimates warm up, and when off). */
static void ll_say(latency_state *l, int path);
static void lat_sleep_servo(latency_state *l, bool on, double margin);
static void lat_sleep_state(latency_state *l, bool on, double margin, bool automatic)
{
    const uint64_t begin = now_ns();
    pthread_mutex_lock(&l->lock);
    if (on) {
        const lat_frame *last = automatic ? lat_frame_if(l, l->max_marker_id) : NULL;
        const uint64_t start = last && last->marker[LM_RS_START] ? last->marker[LM_SIM_START] : 0;
        const uint64_t work = (uint64_t)l->work_ns;
        for (;;) {
            const uint64_t now = now_ns();
            const uint64_t free_at = lat_predict_free(l, now);
            if (!free_at) break;
            const double lead = l->cpu_ns + 2 * l->cpu_dev +
                                (margin >= 0 ? margin : margin < -1.5 ? l->work_ns : reflex_adaptive() ? l->margin_ns : reflex_margin_ns());
            const uint64_t target = (double)free_at > lead ? free_at - (uint64_t)lead : 0;
            /* Never hold a frame longer than two GPU frames or 100 ms. */
            const uint64_t cap = begin + (uint64_t)fmin(2 * l->work_ns, 1e8);
            uint64_t until = ready_frame_deadline(target, start, work, begin, l->work_dev);
            if (until > cap) until = cap;
            if (until <= now + 50000) break;
            ready_frame_wait(&l->frame_wait, &l->lock, &l->cond, until);
        }
    }
    l->pending_sleep_begin = begin;
    l->pending_sleep_end = now_ns();
    ++l->sleeps;
    l->sleep_ns_total += l->pending_sleep_end - begin;
    if (latency_report_s() > 0) {
        if (!l->window_start) l->window_start = begin;
        else if (!l->n && (double)(begin - l->window_start) >= latency_report_s() * 1e9) {
            fprintf(stderr, "READY_LATENCY frames=0 sleeps=%llu sleep_ms_total=%.1f markers=%llu samples=%u/%u presented_id=%llu done_id=%llu\n",
                    (unsigned long long)l->sleeps, l->sleep_ns_total / 1e6, (unsigned long long)l->markers_seen,
                    l->work_samples, l->cpu_samples, (unsigned long long)l->presented_id, (unsigned long long)l->done_id);
            l->window_start = begin;
        }
    }
    pthread_mutex_unlock(&l->lock);
}

/* ------------------------------------------------ driver-level low latency
 * READY_LOW_LATENCY=on|ultra: what the Windows drivers offer for any game (NVIDIA Low Latency
 * Mode, AMD Anti-Lag), which the Linux drivers do not have. Without it a GPU-bound game runs
 * its CPU ahead and frames wait in a queue for the GPU: that wait is latency.
 * The layer holds the game back until a presented frame waits for the GPU only as long as the
 * mode says (pace_feedback measures that wait on every frame and moves the hold):
 *   on     one GPU frame (the drivers' "maximum pre-rendered frames 1");
 *   ultra  a margin (READY_LOW_LATENCY_MARGIN_US, 5 ms): frames arrive just in time.
 * A game whose CPU cannot keep the GPU busy is not held at all: there is no queue to remove.
 * Where the game is held:
 *   - a game with Reflex or Anti-Lag 2 built in sleeps in its own call (the right place: just
 *     before it reads input); the setting switches that on when the game has it off, and the
 *     places below then do not hold it;
 *   - vkWaitForPresentKHR: vkd3d-proton (D3D12) and DXVK (D3D9-11) release the game's Present
 *     when it returns, a number of frames later that the launcher shortens;
 *   - the return of vkQueuePresentKHR, for applications that do not wait for presents. */
static void ll_say(latency_state *l, int path)
{
    pthread_mutex_lock(&l->lock);
    const bool changed = l->ll_path != path;
    l->ll_path = path;
    pthread_mutex_unlock(&l->lock);
    if (!changed) return;
    static const char *const names[] = {"none", "present wait", "present return", "the game's Reflex sleep", "the game's Anti-Lag call"};
    fprintf(stderr, "READY_LOWLATENCY mode=%s paced at %s margin_us=%.0f\n", low_latency_setting() == 2 ? "ultra" : "on",
            names[path], low_latency_margin_ns() / 1000);
}

/* The default Anti-Lag deadline leaves a whole GPU interval plus a margin
 * between input and the estimated end of the preceding frame. If the CPU
 * consistently needs less, move input later by at most half an interval.
 * Allow for CPU jitter and a small error in the GPU prediction. A queued
 * Present can inflate the CPU estimate, so only use it to shorten the lead,
 * never to start earlier than the original deadline. */
static uint64_t lat_input_overlap(const latency_state *l, double margin)
{
    if (!l->al_auto_margin || !l->al_on || margin < 0 || l->work_samples < 12 || l->cpu_samples < 12)
        return 0;
    const double cpu = l->cpu_ns + 2 * l->cpu_dev;
    return (uint64_t)fmin(l->work_ns * 0.5, fmax(0, l->work_ns * 0.95 - cpu));
}

/* Anti-Lag input N can overlap rendering N-1. Anchor it to the estimated
 * end of N-2. A positive overlap can put the deadline after that completion.
 *
 * The completion callback can precede the next Present. Bridge that gap
 * with at most one unpresented interval anchored to the last GPU work,
 * never to the current time. Called with the latency lock held. */
static uint64_t lat_input_deadline(latency_state *l, double margin, uint64_t overlap)
{
    if (l->work_samples < 8 || !l->done_id || l->presented_id < l->done_id ||
        l->max_marker_id <= l->done_id || (!overlap && l->max_marker_id == l->done_id + 1) ||
        l->max_marker_id - l->done_id >= LAT_RING)
        return 0;
    const lat_frame *previous = lat_frame_if(l, l->max_marker_id);
    if (!previous || !previous->marker[LM_SIM_START]) return 0;
    const uint64_t work = (uint64_t)l->work_ns;
    const uint64_t through = l->max_marker_id - 1;
    uint64_t end = l->done_end;
    for (uint64_t id = l->done_id + 1; id <= through; ++id) {
        const lat_frame *f = lat_frame_if(l, id);
        if (!f) return 0;
        if (!f->present) {
            if (id > l->presented_id && f->marker[LM_SIM_START]) end += work;
            break;
        }
        if (f->present > end) end = f->present;
        end += work;
    }
    const double reserve = margin >= 0 ? margin : l->work_ns;
    end += overlap;
    const uint64_t target = reserve < (double)end ? end - (uint64_t)reserve : 0;
    /* Correct excess lead gradually. Count CPU time already elapsed since
     * the previous input and allow up to a quarter interval for catch-up. */
    const uint64_t latest = previous->marker[LM_SIM_START] + work + work / 4;
    return target < latest ? target : latest;
}

static void lat_sleep_servo(latency_state *l, bool on, double margin)
{
    const uint64_t begin = now_ns();
    pthread_mutex_lock(&l->lock);
    l->pace_kind = on ? 1 : 0;
    l->pace_margin_ns = margin;
    if (on) {
        uint64_t deadline = UINT64_MAX;
        for (;;) {
            const uint64_t now = now_ns();
            const uint64_t overlap = lat_input_overlap(l, margin);
            const uint64_t target = lat_input_deadline(l, margin, overlap);
            l->pace_lead_ns = l->work_ns + (margin >= 0 ? margin : l->work_ns) - overlap;
            const uint64_t cap = begin + (uint64_t)fmin(2 * l->work_ns, 1e8);
            /* New observations may shorten this sleep, never extend it. */
            if (cap < deadline) deadline = cap;
            if (target < deadline) deadline = target;
            if (deadline <= now + 50000) break;
            const uint64_t wait = deadline - now;
            const struct timespec pause = {(time_t)(wait / 1000000000u), (long)(wait % 1000000000u)};
            pthread_cond_timedwait_relative_np(&l->cond, &l->lock, &pause);
        }
    }
    l->pending_sleep_begin = begin;
    l->pending_sleep_end = now_ns();
    ++l->sleeps;
    l->sleep_ns_total += l->pending_sleep_end - begin;
    pthread_mutex_unlock(&l->lock);
}

/* The game is about to be let go after presenting frame id (0: no present ids): hold it for the
 * time pace_feedback found (margin < 0: one GPU frame kept queued). shown_guard: also never more
 * than two presented frames not shown yet (display-bound, FIFO). Frames are stamped only when
 * nothing else numbers them (no present ids, no Anti-Lag calls): the release is then taken as
 * the next frame's start. */
static void ll_frame(ready_swapchain *s, latency_state *l, uint64_t id, int mode, bool shown_guard)
{
    const uint64_t begin = now_ns();
    if (shown_guard && id > 2) (void)present_wait_ours(s, id - 2, UINT64_C(100000000));
    pthread_mutex_lock(&l->lock);
    l->pace_kind = 2;
    l->pace_margin_ns = mode == 2 ? low_latency_margin_ns() : -1;
    const uint64_t until = begin + (uint64_t)l->pace_hold_ns;
    pthread_mutex_unlock(&l->lock);
    for (;;) {
        const uint64_t now = now_ns();
        if (until <= now + 50000) break;
        const uint64_t wait = until - now;
        const struct timespec pause = {(time_t)(wait / 1000000000u), (long)(wait % 1000000000u)};
        (void)nanosleep(&pause, NULL);
    }
    pthread_mutex_lock(&l->lock);
    const bool counted = !l->al_used && id == 0;
    l->pending_sleep_begin = begin;
    l->pending_sleep_end = now_ns();
    ++l->sleeps;
    l->sleep_ns_total += l->pending_sleep_end - begin;
    const uint64_t next = counted ? ++l->al_next_id : 0;
    if (counted) l->ll_used = true;
    pthread_mutex_unlock(&l->lock);
    if (!counted) return;
    lat_marker_state(l, next, LM_SIM_START);
    lat_marker_state(l, next, LM_INPUT);
}

/* The game sleeps in its own Reflex or Anti-Lag call (seen in the last second). */
static bool ll_app_paced(latency_state *l, uint64_t now)
{
    pthread_mutex_lock(&l->lock);
    const bool paced = (reflex_enabled() && l->app_sleep_at && now - l->app_sleep_at < UINT64_C(1000000000)) ||
                       (anti_lag_setting() != 0 && l->al_last_wake && now - l->al_last_wake < UINT64_C(1000000000));
    pthread_mutex_unlock(&l->lock);
    return paced;
}

/* vkWaitForPresentKHR for present id on a layer swapchain: true when the low latency mode
 * answered it (the caller returns VK_SUCCESS). */
static bool ll_wait(ready_swapchain *s, uint64_t id, uint64_t timeout)
{
    const int mode = low_latency_setting();
    if (!mode || !id || timeout < UINT64_C(100000000)) return false;
    latency_state *l = lat_get(s);
    if (!l) return false;
    pthread_mutex_lock(&l->lock);
    l->ll_presents_since_wait = 0;
    pthread_mutex_unlock(&l->lock);
    if (ll_app_paced(l, now_ns())) return true; /* the game's own sleep holds it */
    ll_say(l, 1);
    ll_frame(s, l, id, mode, true);
    return true;
}

/* vkQueuePresentKHR is about to return for a present with this id (0 if none): applications
 * that do not wait for presents are held here. */
static void ll_present_return(ready_swapchain *s, uint64_t id)
{
    const int mode = low_latency_setting();
    if (!mode || !s) return;
    latency_state *l = lat_get(s);
    if (!l) return;
    pthread_mutex_lock(&l->lock);
    const bool waits = ++l->ll_presents_since_wait < 4; /* present waits come: held there */
    pthread_mutex_unlock(&l->lock);
    if (waits || ll_app_paced(l, now_ns())) return;
    ll_say(l, 2);
    ll_frame(s, l, id, mode, false);
}

/* GPU timestamps around image i's encode, as host times; false if unavailable. */
static bool lat_encode_times(ready_swapchain *s, uint32_t i, uint64_t *game_end, uint64_t *encode_end)
{
    latency_state *l = atomic_load(&s->lat);
    if (!l || !s->stream_queries) return false;
    uint64_t ticks[2] = {0};
    if (s->GetQueryPoolResults(s->device->device, s->stream_queries, 2 * i, 2, sizeof(ticks), ticks, sizeof(uint64_t),
                               VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return false;
    pthread_mutex_lock(&l->lock);
    *game_end = lat_device_to_host(s, l, ticks[0]);
    *encode_end = lat_device_to_host(s, l, ticks[1]);
    pthread_mutex_unlock(&l->lock);
    return *game_end && *encode_end;
}

/* AMD Anti-Lag bookkeeping used by the present and submit paths (the rest is with
 * VK_NV_low_latency2 below). The last present went to a driver swapchain (zero-copy direct
 * display): the driver sees the frame boundaries, so its own Anti-Lag is used. */
static _Atomic bool al_driver_presents;

/* A layer swapchain of device d presents from queue: it becomes the one Anti-Lag paces. */
static void anti_lag_present(device_record *d, ready_swapchain *s, VkQueue queue)
{
    atomic_store(&al_driver_presents, false);
    const bool anti_lag = d && d->anti_lag && atomic_load(&d->al_seen);
    if (!d || (!anti_lag && !low_latency_setting())) return;
    latency_state *l = lat_get(s);
    if (!l) return;
    if (atomic_exchange(&d->al_lat, l) != l && anti_lag)
        fprintf(stderr, "READY_ANTILAG pacing swapchain=%p queue=%p\n", (void *)s, (void *)queue);
    atomic_store(&d->al_queue, queue);
}



/* ------------------------------------------------ presentation by Ready
 * In a hosted session the game's layer is shown by Ready through CALayerHost, which macOS
 * always composites at its next refresh. Once Ready has admitted the first frame, frames go
 * to Ready as IOSurfaces instead (Wine hosted bridge, RHG_ENGINE_SURFACE_PRESENT) and Ready
 * presents them in a CAMetalLayer of its own window, with display sync only when the game
 * presents with FIFO. Test app, 144 Hz: own layer without sync 2.5 ms from commit to screen,
 * composited 10 ms. Opt-in, READY_PRESENT_HOST_SURFACE=1: in Ready's full-screen Space both paths
 * are direct to display (Instruments) and both swap at a refresh; the hand-off costs ~2.5 ms, so
 * the hosted layer is faster there (Cyberpunk, RTX 3090: encode end to screen 13.8 vs 15.1 ms). */
typedef int (*host_surface_ready_fn)(void);
typedef int (*host_surface_present_fn)(IOSurfaceRef, uint64_t, uint32_t, uint64_t *, uint64_t *);
static host_surface_ready_fn host_surface_ready;
static host_surface_present_fn host_surface_send;
static void host_surface_lookup(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *on = getenv("READY_PRESENT_HOST_SURFACE");
        const char *path = getenv("READY_WINE_HOSTED_BRIDGE");
        if (!(on && !strcmp(on, "1")) || !path || !getenv("READY_WINE_HOSTED")) return;
        void *bridge = dlopen(path, RTLD_NOW | RTLD_NOLOAD);
        if (bridge) {
            host_surface_ready = (host_surface_ready_fn)dlsym(bridge, "ReadyWineHostedSurfaceReady");
            host_surface_send = (host_surface_present_fn)dlsym(bridge, "ReadyWineHostedSurfacePresent");
        }
        fprintf(stderr, "READY_PRESENT host surface bridge=%d functions=%d\n", bridge != NULL,
                host_surface_ready != NULL && host_surface_send != NULL);
    });
}

static bool present_mode_syncs(const ready_swapchain *s, VkPresentModeKHR mode)
{
    (void)s;
    return mode == VK_PRESENT_MODE_FIFO_KHR || mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR ||
           mode == VK_PRESENT_MODE_MAILBOX_KHR;
}

/* Frame `texture` (decoded, BGRA8) through Ready; false: present it the hosted way. */
static bool host_surface_present(ready_swapchain *s, id<MTLTexture> texture, uint64_t latency_id, bool sync)
{
    host_surface_lookup();
    if (!host_surface_send || !host_surface_ready || s->host_off || !texture || !host_surface_ready()) return false;
    const uint32_t k = s->host_next++ % 3;
    if (!s->host_surfaces[k] || IOSurfaceGetWidth(s->host_surfaces[k]) != texture.width ||
        IOSurfaceGetHeight(s->host_surfaces[k]) != texture.height) {
        if (s->host_textures[k]) CFRelease(s->host_textures[k]);
        if (s->host_surfaces[k]) CFRelease(s->host_surfaces[k]);
        s->host_textures[k] = NULL;
        const size_t row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, texture.width * 4);
        NSDictionary *properties = @{(id)kIOSurfaceWidth: @(texture.width), (id)kIOSurfaceHeight: @(texture.height),
                                     (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(row),
                                     (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')};
        s->host_surfaces[k] = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        if (s->host_surfaces[k]) {
            MTLTextureDescriptor *description = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                                   width:texture.width
                                                                                                  height:texture.height
                                                                                               mipmapped:NO];
            description.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            description.storageMode = MTLStorageModeShared;
            id<MTLTexture> shared = [texture.device newTextureWithDescriptor:description iosurface:s->host_surfaces[k] plane:0];
            if (shared) s->host_textures[k] = (void *)CFBridgingRetain(shared);
        }
        if (!s->host_textures[k]) {
            fprintf(stderr, "READY_PRESENT host surface unavailable (IOSurface %ux%u)\n", (unsigned)texture.width, (unsigned)texture.height);
            s->host_off = true;
            return false;
        }
    }
    id<MTLTexture> shared = (__bridge id<MTLTexture>)s->host_textures[k];
    id<MTLCommandBuffer> commands = [s->surface->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(texture.width, texture.height, 1) toTexture:shared destinationSlice:0
         destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    uint64_t shown_frame = 0, shown_ns = 0;
    const int sent = host_surface_send(s->host_surfaces[k], latency_id, sync ? 1u : 0u, &shown_frame, &shown_ns);
    static atomic_uint said, busy;
    if (sent < 0) {
        fprintf(stderr, "READY_PRESENT host surface transport failed: back to the hosted layer\n");
        s->host_off = true;
        return false;
    }
    if (sent == 0 && atomic_fetch_add(&busy, 1) < 5) fprintf(stderr, "READY_PRESENT host surface frame refused (busy)\n");
    if (sent > 0 && atomic_fetch_add(&said, 1) == 0)
        fprintf(stderr, "READY_PRESENT host surface presenting %ux%u sync=%d\n", (unsigned)texture.width, (unsigned)texture.height, sync);
    latency_state *state = atomic_load(&s->lat);
    if (state && shown_frame && shown_ns) lat_on_screen(state, shown_frame, shown_ns);
    return true;
}

static void display(ready_swapchain *s, uint32_t i, ReadyDrawableSample *sample, bool sync)
{
    const uint64_t started = now_ns();
    const NSUInteger width = s->extent.width, height = s->extent.height, row = width * 4;
    /* Never overwrite the single upload buffer before its Metal blit. */
    memcpy(s->upload.contents, s->mapped[i], row * height);
    atomic_store(&stat_last_pixel, *(const uint32_t *)s->mapped[i]);
    @autoreleasepool {
        CAMetalLayer *layer = s->surface->layer;
        if (layer.displaySyncEnabled != sync) layer.displaySyncEnabled = sync;
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        stream_track(sample, drawable);
        if (drawable) {
            id<MTLCommandBuffer> commands = [s->surface->queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
            [blit copyFromBuffer:s->upload sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:row * height
                      sourceSize:MTLSizeMake(width, height, 1) toTexture:drawable.texture destinationSlice:0
                destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            [commands presentDrawable:drawable];
            [commands commit];
            [commands waitUntilCompleted];
        }
    }
    atomic_fetch_add(&stat_display_ns, now_ns() - started);
}

/* Encode the image on the GPU: PRESENT_SRC -> SHADER_READ_ONLY, PyroWave,
 * back to PRESENT_SRC. */
static bool record_encode(ready_swapchain *s, uint32_t i)
{
    device_record *d = s->device;
    VkCommandBuffer cmd = s->encode_commands[i];
    if (d->ResetCommandBuffer(cmd, 0) != VK_SUCCESS) return false;
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (d->BeginCommandBuffer(cmd, &begin) != VK_SUCCESS) return false;
    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT, .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = s->images[i], .subresourceRange = range};
    d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                          0, NULL, 0, NULL, 1, &barrier);
    /* Bitrate changes from Ready apply from this frame. */
    const ReadyStreamPreset preset = stream_requested(s->counters, s->output);
    if (preset.mbps != s->mbps || preset.chroma != s->chroma) {
        stream_set_rate(s, preset);
        stream_publish(s);
        fprintf(stderr, "READY_PRESENT pyrowave rate=%u Mbps budget=%zu bytes/frame\n", preset.mbps, s->budget);
    }
    ready_pyrowave_set_chroma(s->codec, s->chroma);
    gputime_encode_begin(cmd, i);
    if (s->stream_queries) {
        s->CmdResetQueryPool(cmd, s->stream_queries, 2 * i, 2);
        s->CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s->stream_queries, 2 * i);
    }
    const bool recorded = ready_pyrowave_record(s->codec, cmd, s->images[i], s->format, s->extent, s->output, s->budget);
    if (s->stream_queries) s->CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s->stream_queries, 2 * i + 1);
    gputime_encode_end(cmd, i);
    barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                          0, NULL, 0, NULL, 1, &barrier);
    return d->EndCommandBuffer(cmd) == VK_SUCCESS && recorded;
}

static id<CAMetalDrawable> stream_drawable(ready_swapchain *s, bool sync, uint64_t latency_id)
{
    CAMetalLayer *layer = s->surface->layer;
    if (layer.displaySyncEnabled != sync) layer.displaySyncEnabled = sync;
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    /* Either the decoder or the fallback blit will present this drawable. */
    latency_state *state = latency_id ? atomic_load(&s->lat) : NULL;
    if (drawable && state) {
        [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
            const CFTimeInterval at = shown.presentedTime;
            if (at > 0) lat_on_screen(state, latency_id, (uint64_t)(at * 1e9));
        }];
    }
    return drawable;
}

static void display_texture(ready_swapchain *s, id<MTLTexture> texture, uint64_t latency_id, bool sync,
                            id<CAMetalDrawable> drawable, ReadyDrawableSample *sample, double at)
{
    const uint64_t started = now_ns();
    if (!drawable && host_surface_present(s, texture, latency_id, sync)) {
        atomic_fetch_add(&stat_display_ns, now_ns() - started);
        return;
    }
    @autoreleasepool {
        /* Only the hosted-surface route can need a drawable after decode. */
        if (!drawable && host_surface_send) {
            drawable = stream_drawable(s, sync, latency_id);
            stream_track(sample, drawable);
        }
        if (drawable) {
            id<MTLCommandBuffer> commands = [s->surface->queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
            const NSUInteger width = MIN(texture.width, drawable.texture.width);
            const NSUInteger height = MIN(texture.height, drawable.texture.height);
            if (texture.storageMode == MTLStorageModeShared) {
                uint32_t pixel = 0;
                [texture getBytes:&pixel bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
                atomic_store(&stat_last_pixel, pixel);
            }
            [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(width, height, 1) toTexture:drawable.texture destinationSlice:0
                 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            if (at > 0) [commands presentDrawable:drawable atTime:at];
            else [commands presentDrawable:drawable];
            [commands commit];
            [commands waitUntilScheduled];
        }
    }
    atomic_fetch_add(&stat_display_ns, now_ns() - started);
}

/* -------------------------------------------------------- present timing
 * Swapchains the layer presents itself (Ready's window through PyroWave or
 * the framebuffer copy, and monitor swapchains it bridges) have no driver
 * swapchain behind the application's handle, so the layer answers the
 * timing extensions from its own presentation:
 *   QUEUE_OPERATIONS_END  the application's rendering for the image is done
 *   REQUEST_DEQUEUED      the layer starts presenting it
 *   IMAGE_FIRST_PIXEL_OUT / _VISIBLE  it was handed to the display (window
 *                          compositor or the monitor's swapchain)
 * Times are nanoseconds of one clock (CLOCK_UPTIME_RAW): the swapchain's
 * local time domain, which vkGetCalibratedTimestampsKHR relates to others.
 * Requested target times are honored by waiting before display. */
#define LAYER_TIME_DOMAIN_ID UINT64_C(1)
static pthread_mutex_t timing_lock = PTHREAD_MUTEX_INITIALIZER;

static const VkPresentStageFlagsEXT timing_stage_order[4] = {
    VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT, VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT,
    VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT, VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT};

/* At present: the requests in the application's pNext chain for swapchain n. */
static VkResult timing_begin(ready_swapchain *s, uint32_t image, const VkPresentInfoKHR *info, uint32_t n)
{
    const VkPresentTimingInfoEXT *timing = NULL;
    const VkPresentTimeGOOGLE *google = NULL;
    for (const VkBaseInStructure *next = info ? info->pNext : NULL; next; next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT) {
            const VkPresentTimingsInfoEXT *timings = (const VkPresentTimingsInfoEXT *)next;
            if (timings->pTimingInfos && n < timings->swapchainCount) timing = &timings->pTimingInfos[n];
        } else if (next->sType == VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE) {
            const VkPresentTimesInfoGOOGLE *times = (const VkPresentTimesInfoGOOGLE *)next;
            if (times->pTimes && n < times->swapchainCount) google = &times->pTimes[n];
        }
    }
    pthread_mutex_lock(&timing_lock);
    s->image_timing[image] = -1;
    s->image_google[image] = google != NULL;
    if (google) { s->image_google_id[image] = google->presentID; s->image_google_desired[image] = google->desiredPresentTime; }
    VkResult result = VK_SUCCESS;
    if (timing && (timing->presentStageQueries || timing->targetTime)) {
        if (s->timing_count >= s->timing_capacity) result = VK_ERROR_PRESENT_TIMING_QUEUE_FULL_EXT;
        else {
            struct present_timing_entry *entry = &s->timings[s->timing_count];
            *entry = (struct present_timing_entry){.present_id = present_id_for(info, n), .target = timing->targetTime,
                                                   .requested = timing->presentStageQueries, .flags = timing->flags};
            s->image_timing[image] = (int32_t)s->timing_count++;
        }
    }
    pthread_mutex_unlock(&timing_lock);
    return result;
}

static void timing_stage(ready_swapchain *s, uint32_t image, VkPresentStageFlagsEXT stage)
{
    const uint64_t now = now_ns();
    pthread_mutex_lock(&timing_lock);
    const int32_t at = s->image_timing[image];
    if (at >= 0 && (uint32_t)at < s->timing_count) {
        struct present_timing_entry *entry = &s->timings[at];
        for (unsigned k = 0; k < 4; ++k)
            if ((stage & timing_stage_order[k]) && !(entry->recorded & timing_stage_order[k])) {
                entry->times[k] = now;
                entry->recorded |= timing_stage_order[k];
            }
    }
    pthread_mutex_unlock(&timing_lock);
}

/* Before display: hold the image until the application's target time. */
static void timing_wait_target(ready_swapchain *s, uint32_t image)
{
    uint64_t target = 0;
    pthread_mutex_lock(&timing_lock);
    const int32_t at = s->image_timing[image];
    if (at >= 0 && (uint32_t)at < s->timing_count) {
        const struct present_timing_entry *entry = &s->timings[at];
        if (entry->target)
            target = (entry->flags & VK_PRESENT_TIMING_INFO_PRESENT_AT_RELATIVE_TIME_BIT_EXT)
                         ? (s->last_shown_ns ? s->last_shown_ns + entry->target : 0) : entry->target;
    }
    const uint64_t google_target = s->image_google[image] ? s->image_google_desired[image] : 0;
    pthread_mutex_unlock(&timing_lock);
    if (google_target > target) target = google_target;
    const uint64_t now = now_ns();
    if (target > now && target - now < UINT64_C(1000000000)) {
        const uint64_t wait = target - now;
        const struct timespec pause = {(time_t)(wait / 1000000000u), (long)(wait % 1000000000u)};
        (void)nanosleep(&pause, NULL);
    }
}

/* The image was handed to the display (or its present failed: complete, no times). */
static void timing_shown_at(ready_swapchain *s, uint32_t image, bool shown, uint64_t now)
{
    pthread_mutex_lock(&timing_lock);
    const int32_t at = s->image_timing[image];
    if (at >= 0 && (uint32_t)at < s->timing_count) {
        struct present_timing_entry *entry = &s->timings[at];
        if (shown)
            for (unsigned k = 0; k < 4; ++k)
                if (!(entry->recorded & timing_stage_order[k])) { entry->times[k] = now; entry->recorded |= timing_stage_order[k]; }
        entry->complete = true;
    }
    s->image_timing[image] = -1;
    if (shown && s->image_google[image]) {
        if (!s->google) s->google = calloc(GOOGLE_TIMING_KEEP, sizeof(*s->google));
        if (s->google) {
            if (s->google_count == GOOGLE_TIMING_KEEP) {
                memmove(s->google, s->google + 1, (GOOGLE_TIMING_KEEP - 1) * sizeof(*s->google));
                --s->google_count;
            }
            const uint64_t desired = s->image_google_desired[image];
            s->google[s->google_count++] = (struct google_timing_entry){
                .id = s->image_google_id[image], .desired = desired, .actual = now,
                .earliest = desired && desired < now ? desired : now,
                .margin = desired && desired < now ? now - desired : 0};
        }
    }
    s->image_google[image] = false;
    if (shown) s->last_shown_ns = now;
    pthread_mutex_unlock(&timing_lock);
}
static void timing_shown(ready_swapchain *s, uint32_t image, bool shown) { timing_shown_at(s, image, shown, now_ns()); }

static VKAPI_ATTR VkResult VKAPI_CALL set_present_timing_queue_size(VkDevice device, VkSwapchainKHR swapchain, uint32_t size)
{
    ready_swapchain *s = swapchain_from(swapchain);
    if (!s) {
        PFN_vkSetSwapchainPresentTimingQueueSizeEXT next_fn =
            (PFN_vkSetSwapchainPresentTimingQueueSizeEXT)dtrace_next(device, "vkSetSwapchainPresentTimingQueueSizeEXT");
        return next_fn ? next_fn(device, swapchain, size) : VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    VkResult result = VK_SUCCESS;
    fprintf(stderr, "READY_PRESENT timing queue_size=%u swapchain=%p display=%d\n", size, (void *)s, s->display);
    pthread_mutex_lock(&timing_lock);
    if (size < s->timing_count) result = VK_NOT_READY;
    else {
        struct present_timing_entry *grown = realloc(s->timings, (size ? size : 1) * sizeof(*grown));
        if (!grown) result = VK_ERROR_OUT_OF_HOST_MEMORY;
        else { s->timings = grown; s->timing_capacity = size; }
    }
    pthread_mutex_unlock(&timing_lock);
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL get_swapchain_timing_properties(VkDevice device, VkSwapchainKHR swapchain,
                                                                       VkSwapchainTimingPropertiesEXT *properties,
                                                                       uint64_t *counter)
{
    ready_swapchain *s = swapchain_from(swapchain);
    if (!s) {
        PFN_vkGetSwapchainTimingPropertiesEXT next_fn =
            (PFN_vkGetSwapchainTimingPropertiesEXT)dtrace_next(device, "vkGetSwapchainTimingPropertiesEXT");
        return next_fn ? next_fn(device, swapchain, properties, counter) : VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    if (properties) { properties->refreshDuration = s->refresh_ns; properties->refreshInterval = s->refresh_ns; }
    if (counter) *counter = 1;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL get_swapchain_time_domain_properties(VkDevice device, VkSwapchainKHR swapchain,
                                                                            VkSwapchainTimeDomainPropertiesEXT *properties,
                                                                            uint64_t *counter)
{
    ready_swapchain *s = swapchain_from(swapchain);
    if (!s) {
        PFN_vkGetSwapchainTimeDomainPropertiesEXT next_fn =
            (PFN_vkGetSwapchainTimeDomainPropertiesEXT)dtrace_next(device, "vkGetSwapchainTimeDomainPropertiesEXT");
        return next_fn ? next_fn(device, swapchain, properties, counter) : VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    if (counter) *counter = 1;
    if (!properties) return VK_SUCCESS;
    if (!properties->pTimeDomains && !properties->pTimeDomainIds) { properties->timeDomainCount = 1; return VK_SUCCESS; }
    if (properties->timeDomainCount < 1) return VK_INCOMPLETE;
    properties->timeDomainCount = 1;
    if (properties->pTimeDomains) properties->pTimeDomains[0] = VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT;
    if (properties->pTimeDomainIds) properties->pTimeDomainIds[0] = LAYER_TIME_DOMAIN_ID;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL get_past_presentation_timing(VkDevice device, const VkPastPresentationTimingInfoEXT *info,
                                                                    VkPastPresentationTimingPropertiesEXT *properties)
{
    ready_swapchain *s = info ? swapchain_from(info->swapchain) : NULL;
    if (!s) {
        PFN_vkGetPastPresentationTimingEXT next_fn =
            (PFN_vkGetPastPresentationTimingEXT)dtrace_next(device, "vkGetPastPresentationTimingEXT");
        return next_fn ? next_fn(device, info, properties) : VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    if (!properties) return VK_ERROR_UNKNOWN;
    const bool partial = info->flags & VK_PAST_PRESENTATION_TIMING_ALLOW_PARTIAL_RESULTS_BIT_EXT;
    properties->timingPropertiesCounter = 1;
    properties->timeDomainsCounter = 1;
    pthread_mutex_lock(&timing_lock);
    /* Results are reported in present order: complete ones from the front
     * (and, when allowed, partial ones after them). */
    uint32_t available = 0;
    while (available < s->timing_count && (s->timings[available].complete || partial)) ++available;
    if (!properties->pPresentationTimings) {
        properties->presentationTimingCount = available;
        pthread_mutex_unlock(&timing_lock);
        return VK_SUCCESS;
    }
    const uint32_t reported = properties->presentationTimingCount < available ? properties->presentationTimingCount : available;
    uint32_t removed = 0;
    for (uint32_t r = 0; r < reported; ++r) {
        const struct present_timing_entry *entry = &s->timings[r];
        VkPastPresentationTimingEXT *out = &properties->pPresentationTimings[r];
        out->presentId = entry->present_id;
        out->targetTime = entry->target;
        out->timeDomain = VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT;
        out->timeDomainId = LAYER_TIME_DOMAIN_ID;
        out->reportComplete = entry->complete;
        uint32_t stages = 0;
        for (unsigned k = 0; k < 4; ++k) {
            if (!(entry->requested & timing_stage_order[k])) continue;
            if (out->pPresentStages && stages < out->presentStageCount)
                out->pPresentStages[stages] = (VkPresentStageTimeEXT){timing_stage_order[k],
                                                                      (entry->recorded & timing_stage_order[k]) ? entry->times[k] : 0};
            ++stages;
        }
        if (out->presentStageCount > stages || !out->pPresentStages) out->presentStageCount = stages;
        if (entry->complete && removed == r) ++removed;   /* complete results leave the queue once reported */
    }
    if (removed) {
        memmove(s->timings, s->timings + removed, (s->timing_count - removed) * sizeof(*s->timings));
        s->timing_count -= removed;
        for (uint32_t k = 0; k < MAX_IMAGES; ++k)
            if (s->image_timing[k] >= 0) s->image_timing[k] = s->image_timing[k] >= (int32_t)removed ? s->image_timing[k] - (int32_t)removed : -1;
    }
    properties->presentationTimingCount = reported;
    pthread_mutex_unlock(&timing_lock);
    return reported < available ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL get_refresh_cycle_duration(VkDevice device, VkSwapchainKHR swapchain,
                                                                 VkRefreshCycleDurationGOOGLE *properties)
{
    ready_swapchain *s = swapchain_from(swapchain);
    if (!s) {
        PFN_vkGetRefreshCycleDurationGOOGLE next_fn =
            (PFN_vkGetRefreshCycleDurationGOOGLE)dtrace_next(device, "vkGetRefreshCycleDurationGOOGLE");
        return next_fn ? next_fn(device, swapchain, properties) : VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    if (properties) properties->refreshDuration = s->refresh_ns;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL get_past_presentation_timing_google(VkDevice device, VkSwapchainKHR swapchain, uint32_t *count,
                                                                          VkPastPresentationTimingGOOGLE *timings)
{
    ready_swapchain *s = swapchain_from(swapchain);
    if (!s) {
        PFN_vkGetPastPresentationTimingGOOGLE next_fn =
            (PFN_vkGetPastPresentationTimingGOOGLE)dtrace_next(device, "vkGetPastPresentationTimingGOOGLE");
        return next_fn ? next_fn(device, swapchain, count, timings) : VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    if (!count) return VK_ERROR_UNKNOWN;
    pthread_mutex_lock(&timing_lock);
    if (!timings) { *count = s->google_count; pthread_mutex_unlock(&timing_lock); return VK_SUCCESS; }
    const uint32_t reported = *count < s->google_count ? *count : s->google_count;
    for (uint32_t r = 0; r < reported; ++r)
        timings[r] = (VkPastPresentationTimingGOOGLE){s->google[r].id, s->google[r].desired, s->google[r].actual,
                                                      s->google[r].earliest, s->google[r].margin};
    const bool incomplete = reported < s->google_count;
    if (reported) {
        memmove(s->google, s->google + reported, (s->google_count - reported) * sizeof(*s->google));
        s->google_count -= reported;
    }
    *count = reported;
    pthread_mutex_unlock(&timing_lock);
    return incomplete ? VK_INCOMPLETE : VK_SUCCESS;
}

/* VK_EXT_display_control: the vertical blanks of the output since the swapchain began. */
static VKAPI_ATTR VkResult VKAPI_CALL get_swapchain_counter(VkDevice device, VkSwapchainKHR swapchain,
                                                            VkSurfaceCounterFlagBitsEXT counter, uint64_t *value)
{
    ready_swapchain *s = swapchain_from(swapchain);
    if (!s) {
        PFN_vkGetSwapchainCounterEXT next_fn = (PFN_vkGetSwapchainCounterEXT)dtrace_next(device, "vkGetSwapchainCounterEXT");
        return next_fn ? next_fn(device, swapchain, counter, value) : VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    if (counter != VK_SURFACE_COUNTER_VBLANK_BIT_EXT || !value) return VK_ERROR_UNKNOWN;
    *value = s->refresh_ns ? (now_ns() - s->created_ns) / s->refresh_ns : 0;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL get_swapchain_status(VkDevice device, VkSwapchainKHR swapchain)
{
    ready_swapchain *s = swapchain_from(swapchain);
    if (!s) {
        PFN_vkGetSwapchainStatusKHR next_fn = (PFN_vkGetSwapchainStatusKHR)dtrace_next(device, "vkGetSwapchainStatusKHR");
        return next_fn ? next_fn(device, swapchain) : VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    const int failed = atomic_load(&s->sticky_error);
    return failed != VK_SUCCESS ? (VkResult)failed : VK_SUCCESS;
}

/* VK_AMD_display_native_hdr: local dimming of the monitor. The layer's
 * window has none; a bridged monitor swapchain passes it to the driver's. */
static VKAPI_ATTR void VKAPI_CALL set_local_dimming(VkDevice device, VkSwapchainKHR swapchain, VkBool32 enable)
{
    ready_swapchain *s = swapchain_from(swapchain);
    if (s && !s->display) return;
    PFN_vkSetLocalDimmingAMD next_fn = (PFN_vkSetLocalDimmingAMD)dtrace_next(device, "vkSetLocalDimmingAMD");
    if (next_fn) next_fn(device, s ? s->native : swapchain, enable);
}

/* Calibrated timestamps that name a layer swapchain's local time domain are
 * sampled here (the swapchain's clock); the others go to the driver, in the
 * same call. */
static VkResult calibrated_timestamps(VkDevice device, const char *name, uint32_t count, const VkCalibratedTimestampInfoKHR *infos,
                                      uint64_t *timestamps, uint64_t *deviation)
{
    PFN_vkGetCalibratedTimestampsKHR next_fn = (PFN_vkGetCalibratedTimestampsKHR)dtrace_next(device, name);
    bool ours[64] = {false};
    uint32_t own = 0;
    for (uint32_t i = 0; i < count && i < 64; ++i) {
        if (infos[i].timeDomain != VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT && infos[i].timeDomain != VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT)
            continue;
        for (const VkBaseInStructure *next = infos[i].pNext; next; next = next->pNext)
            if (next->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO_EXT &&
                swapchain_from(((const VkSwapchainCalibratedTimestampInfoEXT *)next)->swapchain)) { ours[i] = true; ++own; }
    }
    if (!own) return next_fn ? next_fn(device, count, infos, timestamps, deviation) : VK_ERROR_EXTENSION_NOT_PRESENT;
    if (count > 64) return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkCalibratedTimestampInfoKHR others[64];
    uint64_t other_values[64];
    uint32_t other_count = 0;
    for (uint32_t i = 0; i < count; ++i) if (!ours[i]) others[other_count++] = infos[i];
    const uint64_t before = now_ns();
    uint64_t driver_deviation = 0;
    VkResult result = VK_SUCCESS;
    if (other_count) {
        if (!next_fn) return VK_ERROR_EXTENSION_NOT_PRESENT;
        result = next_fn(device, other_count, others, other_values, &driver_deviation);
        if (result != VK_SUCCESS) return result;
    }
    const uint64_t after = now_ns();
    for (uint32_t i = 0, o = 0; i < count; ++i) timestamps[i] = ours[i] ? before + (after - before) / 2 : other_values[o++];
    if (deviation) *deviation = (after - before) / 2 + driver_deviation;
    return result;
}
static VKAPI_ATTR VkResult VKAPI_CALL calibrated_timestamps_khr(VkDevice device, uint32_t count, const VkCalibratedTimestampInfoKHR *infos,
                                                                uint64_t *timestamps, uint64_t *deviation)
{ return calibrated_timestamps(device, "vkGetCalibratedTimestampsKHR", count, infos, timestamps, deviation); }
static VKAPI_ATTR VkResult VKAPI_CALL calibrated_timestamps_ext(VkDevice device, uint32_t count, const VkCalibratedTimestampInfoKHR *infos,
                                                                uint64_t *timestamps, uint64_t *deviation)
{ return calibrated_timestamps(device, "vkGetCalibratedTimestampsEXT", count, infos, timestamps, deviation); }

/* Both synchronous and worker-driven presentation can decode directly
 * into the layer's writable drawable. The extra texture and blit are only
 * needed for the hosted-surface option or an incompatible drawable. */
static bool show_pyrowave(ready_swapchain *s, uint32_t i, uint64_t submitted, uint64_t gpu_done,
                          uint64_t latency_id, bool sync)
{
    const uint64_t decode_start = now_ns();
    const size_t bytes = ready_pyrowave_packetize(s->codec);
    const uint64_t packet_end = now_ns();
    if (!bytes) s->codec_failed = true;
    // The encoder mapping is now free. No Metal submission or window
    // acquisition holds it. The worker exclusively owns the prepared packet.
    if (s->async) dispatch_semaphore_signal((__bridge dispatch_semaphore_t)s->codec_free);
    if (!bytes) {
        fprintf(stderr, "READY_PRESENT pyrowave packet preparation failed; using framebuffer\n");
        return false;
    }
    host_surface_lookup();
    id<CAMetalDrawable> drawable = !host_surface_send ? stream_drawable(s, sync, latency_id) : nil;
    if (!drawable && !host_surface_send) return false;
    const uint64_t acquired = now_ns();
    const double at = readyStreamTarget(s->av, s->present_ns[i], acquired, s->refresh_ns,
                                        sync && readyStreamMayWait(s->policy) && !low_latency_setting());
    ReadyDrawableSample *sample = s->counterLease ? [ReadyDrawableSample new] : nil;
    stream_track(sample, drawable);
    id<MTLTexture> target = drawable.texture;
    id<MTLTexture> texture = (__bridge_transfer id<MTLTexture>)ready_pyrowave_decode(
        s->codec, bytes, (__bridge void *)drawable, at);
    if (!texture) {
        fprintf(stderr, "READY_PRESENT pyrowave decode failed; using framebuffer\n");
        s->codec_failed = true;
        return false;
    }
    const uint64_t display_start = now_ns();
    if (drawable && present_trace())
        fprintf(stderr, "READY_PYROWAVE direct_drawable=%d\n", texture == target);
    if (texture != target) display_texture(s, texture, latency_id, sync, drawable, sample, at);
    if (latency_id) lat_shown(s, latency_id, now_ns());
    atomic_fetch_add(&stat_presented, 1);
    atomic_fetch_add(&stat_pyrowave_frames, 1);
    atomic_fetch_add(&stat_pyrowave_bytes, bytes);
    stream_frame(sample, s, i, (ReadyStreamTiming){
        .submit = submitted, .fence = gpu_done, .packetStart = decode_start, .packetEnd = packet_end,
        .acquire = packet_end, .drawable = acquired, .decoded = display_start, .bytes = (uint32_t)bytes});
    return true;
}

/* Worker side: wait for the encode/copy of image i, then decode and display. */
static void present_job(ready_swapchain *s, uint32_t i, bool encode, uint64_t submitted, uint64_t latency_id, bool sync,
                        bool discarded)
{
    device_record *d = s->device;
    VkResult result = VK_SUCCESS;
    unsigned slices = 0;
    for (;;) {
        result = d->WaitForFences(d->device, 1, &s->fences[i], VK_TRUE, UINT64_C(100000000));
        if (result != VK_TIMEOUT) break;
        if (d->GetFenceStatus(d->device, s->fences[i]) == VK_SUCCESS) { result = VK_SUCCESS; break; }
        if (++slices >= 50) break;
    }
    const uint64_t gpu_done = now_ns();
    atomic_fetch_add(&stat_copy_ns, gpu_done - submitted);
    if (result == VK_SUCCESS && encode) gputime_encode_done(i);
    if (result == VK_SUCCESS && latency_id && atomic_load(&s->lat)) {
        uint64_t game_end = 0, encode_end = 0;
        if (!encode || !lat_encode_times(s, i, &game_end, &encode_end)) game_end = encode_end = gpu_done;
        lat_gpu_done(s, latency_id, game_end, encode_end);
    }
    gputime_frame();
    if (result == VK_SUCCESS && !discarded) {
        timing_stage(s, i, VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT | VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT);
        timing_wait_target(s, i);
    }
    bool shown = false;
    dispatch_semaphore_t codec_free = (__bridge dispatch_semaphore_t)s->codec_free;
    if (result != VK_SUCCESS) {
        fprintf(stderr, "READY_PRESENT async frame=%llu image=%u wait=%d\n",
                (unsigned long long)atomic_load(&stat_presented), i, result);
        int expected = VK_SUCCESS;
        atomic_compare_exchange_strong(&s->sticky_error, &expected, result == VK_TIMEOUT ? VK_ERROR_DEVICE_LOST : result);
        if (encode) dispatch_semaphore_signal(codec_free);
    } else if (discarded) {
        /* Only the wait semaphore was consumed. No image read or Metal handoff. */
    } else if (encode) {
        shown = show_pyrowave(s, i, submitted, gpu_done, latency_id, sync);
    } else {
        const uint64_t display_start = now_ns();
        ReadyDrawableSample *sample = s->counterLease ? [ReadyDrawableSample new] : nil;
        display(s, i, sample, sync);
        shown = true;
        atomic_fetch_add(&stat_presented, 1);
        stream_frame(sample, s, i, (ReadyStreamTiming){.submit = submitted, .fence = gpu_done, .decoded = display_start});
    }
    timing_shown(s, i, shown);
    present_complete(s, s->image_present_id[i]);
    if (!discarded) ready_arm_release(&s->flow);
    dispatch_semaphore_signal((__bridge dispatch_semaphore_t)s->image_free[i]);
}

/* An asynchronous caller owns the per-image slot and, unless discarded, one flight
 * permit. Serialize encoder access until its packet has been copied. */
static VkResult submit_stream(ready_swapchain *s, uint32_t i, uint32_t wait_count, const VkSemaphore *waits,
                              bool discarded, bool *encoded, uint64_t *submitted)
{
    device_record *d = s->device;
    bool encode = !discarded && s->codec && !s->codec_failed;
    dispatch_semaphore_t codec_free = (__bridge dispatch_semaphore_t)s->codec_free;
    if (encode && codec_free && dispatch_semaphore_wait(codec_free, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)))
        return VK_ERROR_DEVICE_LOST;
    if (encode && s->codec_failed) {
        if (codec_free) dispatch_semaphore_signal(codec_free);
        encode = false;
    }
    if (encode && !record_encode(s, i)) {
        fprintf(stderr, "READY_PRESENT pyrowave record failed; using framebuffer\n");
        s->codec_failed = true;
        if (codec_free) dispatch_semaphore_signal(codec_free);
        encode = false;
    }
    if (!encode && !discarded) {
        const VkResult copy = ensure_framebuffer_copy(s);
        if (copy != VK_SUCCESS) return copy;
    }
    VkPipelineStageFlags stages[16];
    VkPipelineStageFlags *flags = wait_count <= 16 ? stages : calloc(wait_count, sizeof(*flags));
    if (!flags) {
        if (encode && codec_free) dispatch_semaphore_signal(codec_free);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    for (uint32_t w = 0; w < wait_count; ++w) flags[w] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = wait_count, .pWaitSemaphores = waits,
        .pWaitDstStageMask = flags, .commandBufferCount = discarded ? 0u : 1u,
        .pCommandBuffers = discarded ? NULL : encode ? &s->encode_commands[i] : &s->commands[i]};
    VkResult result = d->ResetFences(d->device, 1, &s->fences[i]);
    if (result == VK_SUCCESS) {
        pthread_mutex_t *mutex = encode ? s->encode_lock : s->copy_lock;
        VkQueue queue = encode ? s->encode_queue : s->copy_queue;
        *submitted = now_ns();
        pthread_mutex_lock(mutex);
        result = d->QueueSubmit(queue, 1, &submit, s->fences[i]);
        pthread_mutex_unlock(mutex);
        s->last_queue = queue;
        s->last_lock = mutex;
    }
    if (flags != stages) free(flags);
    if (result != VK_SUCCESS && encode && codec_free) dispatch_semaphore_signal(codec_free);
    *encoded = encode;
    return result;
}

static void signal_present_fence(ready_swapchain *s, VkFence fence);

static void cancel_stream_job(ready_swapchain *s, uint32_t i, VkResult failure, bool discarded)
{
    int expected = VK_SUCCESS;
    atomic_compare_exchange_strong(&s->sticky_error, &expected, failure);
    timing_shown(s, i, false);
    present_complete(s, s->image_present_id[i]);
    if (!discarded) ready_arm_release(&s->flow);
    dispatch_semaphore_signal((__bridge dispatch_semaphore_t)s->image_free[i]);
}

/* Consume application-owned semaphores before returning to the caller.
 * Only the private semaphore lives across the asynchronous selection. */
static VkResult enqueue_mailbox(ready_swapchain *s, uint32_t i, uint32_t count, const VkSemaphore *waits)
{
    device_record *d = s->device;
    VkPipelineStageFlags stages[16];
    VkPipelineStageFlags *flags = count <= 16 ? stages : calloc(count, sizeof(*flags));
    if (!flags) return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t w = 0; w < count; ++w) flags[w] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = count, .pWaitSemaphores = waits,
        .pWaitDstStageMask = flags, .signalSemaphoreCount = 1, .pSignalSemaphores = &s->mailbox_wait[i]};
    pthread_mutex_lock(&d->queue_lock);
    VkResult result = d->QueueSubmit(d->queue, 1, &submit, VK_NULL_HANDLE);
    pthread_mutex_unlock(&d->queue_lock);
    if (flags != stages) free(flags);
    return result;
}

static VkResult present_async(ready_swapchain *s, uint32_t i, uint32_t wait_count, const VkSemaphore *waits,
                              VkFence present_fence)
{
    const uint64_t presented = now_ns();
    const dispatch_time_t limit = dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC);
    const bool deferred = s->mailbox_wait[i] != VK_NULL_HANDLE;
    const bool mailbox = deferred && s->image_mode[i] == VK_PRESENT_MODE_MAILBOX_KHR;
    dispatch_queue_t worker = (__bridge dispatch_queue_t)s->worker;
    /* A FIFO or immediate transition is an ordering boundary. A subsequent
     * mailbox frame must never supersede a frame before that boundary. */
    if (deferred && !mailbox && atomic_load(&s->flow.pending)) dispatch_sync(worker, ^{});
    if (!ready_arm_submit(&s->flow, i, mailbox, limit)) {
        dispatch_semaphore_signal((__bridge dispatch_semaphore_t)s->image_free[i]);
        return VK_ERROR_DEVICE_LOST;
    }
    s->present_ns[i] = presented;
    const uint64_t latency_id = atomic_load(&s->lat) || latency_report_s() > 0 || low_latency_setting()
        ? lat_present(s, s->image_present_id[i], presented, i) : 0;
    const bool sync = present_mode_syncs(s, s->image_mode[i]);
    bool encode = false;
    uint64_t submitted = 0;
    VkResult result = deferred ? enqueue_mailbox(s, i, wait_count, waits)
                               : submit_stream(s, i, wait_count, waits, false, &encode, &submitted);
    if (result != VK_SUCCESS) {
        if (mailbox) ready_arm_claim(&s->flow, i);
        cancel_stream_job(s, i, result, false);
        return result;
    }
    dispatch_group_async(s->device->stream_jobs, worker, ^{
        @autoreleasepool {
            const bool discarded = mailbox && !ready_arm_claim(&s->flow, i);
            bool compressed = encode;
            uint64_t started = submitted;
            if (deferred) {
                VkResult status = submit_stream(s, i, 1, &s->mailbox_wait[i], discarded, &compressed, &started);
                if (status != VK_SUCCESS) {
                    /* The application waits were already consumed by the
                     * bridge. Release its present fence on that same queue. */
                    if (status != VK_ERROR_DEVICE_LOST && present_fence) {
                        s->last_queue = s->device->queue;
                        s->last_lock = &s->device->queue_lock;
                        signal_present_fence(s, present_fence);
                    }
                    cancel_stream_job(s, i, status, discarded);
                    return;
                }
                signal_present_fence(s, present_fence);
            }
            present_job(s, i, compressed, started, latency_id, sync, discarded);
        }
    });
    return VK_SUCCESS;
}

/* VK_EXT_swapchain_maintenance1 / VK_KHR_swapchain_maintenance1 present
 * fences: signaled once the present no longer uses the application's
 * resources (its semaphores and the presented image). A fence-only submit on
 * the queue that ran the present's GPU work signals after that work. */
static VkFence present_fence_for(const VkPresentInfoKHR *info, uint32_t n)
{
    for (const VkBaseInStructure *next = info->pNext; next; next = next->pNext)
        if (next->sType == (VkStructureType)1000275001 /* SWAPCHAIN_PRESENT_FENCE_INFO */) {
            const VkSwapchainPresentFenceInfoEXT *fences = (const VkSwapchainPresentFenceInfoEXT *)next;
            return fences->pFences && n < fences->swapchainCount ? fences->pFences[n] : VK_NULL_HANDLE;
        }
    return VK_NULL_HANDLE;
}
static void signal_present_fence(ready_swapchain *s, VkFence fence)
{
    if (!fence || !s->last_queue) return;
    if (s->last_lock) pthread_mutex_lock(s->last_lock);
    const VkResult result = s->device->QueueSubmit(s->last_queue, 0, NULL, fence);
    if (s->last_lock) pthread_mutex_unlock(s->last_lock);
    if (result != VK_SUCCESS) fprintf(stderr, "READY_PRESENT present_fence signal=%d\n", result);
}
static VKAPI_ATTR VkResult VKAPI_CALL release_swapchain_images(VkDevice device, const VkReleaseSwapchainImagesInfoEXT *info)
{
    ready_swapchain *s = info ? swapchain_from(info->swapchain) : NULL;
    if (s && s->port) {
        for (uint32_t i = 0; i < info->imageIndexCount; ++i) ready_port_api_v1()->cancel(s->port, info->pImageIndices[i]);
        return VK_SUCCESS;
    }
    if (s) return VK_SUCCESS; /* acquisition is round-robin: released images come back in turn */
    device_record *d = find_device(device);
    PFN_vkReleaseSwapchainImagesEXT native = d ? (PFN_vkReleaseSwapchainImagesEXT)d->GetDeviceProcAddr(device, "vkReleaseSwapchainImagesEXT") : NULL;
    if (!native && d) native = (PFN_vkReleaseSwapchainImagesEXT)d->GetDeviceProcAddr(device, "vkReleaseSwapchainImagesKHR");
    return native ? native(device, info) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

#include "ReadyVulkanPresentPort.inc"

/* ------------------------------------------- Reflex on the driver's own swapchain
 * Direct monitor output hands the game the driver's swapchain (no copy). The driver's own Reflex
 * does not hold the game back enough in Ready (RTX 3090, Cyberpunk 4K DLSS Q, 2026-12-10: sim to
 * GPU end 75 ms, GPU 85 % busy, 35.4 fps; without Reflex 131 ms and 41.0 fps; the layer's Reflex on
 * the bridged copy 38 ms at 39.4 fps), so by default the layer's Reflex runs here too:
 * VK_NV_low_latency2 calls on that swapchain go to a shadow record (never handed out), and each
 * present first goes through a two-timestamp submission on the layer's queue that waits for the
 * game's work; its first timestamp is the end of the game's frame. READY_DISPLAY_REFLEX=driver
 * forwards everything to the driver instead. */
typedef struct direct_reflex {
    VkSwapchainKHR native;
    ready_swapchain *s;
    VkCommandPool pool;
    VkCommandBuffer cmd[MAX_IMAGES];
    VkFence fence[MAX_IMAGES];
    VkSemaphore done[MAX_IMAGES];
    bool used[MAX_IMAGES];
    PFN_vkCreateSemaphore CreateSemaphore;
    PFN_vkDestroySemaphore DestroySemaphore;
} direct_reflex;
static pthread_mutex_t direct_reflex_lock = PTHREAD_MUTEX_INITIALIZER;
static direct_reflex *direct_reflexes[4];

static bool direct_reflex_wanted(void)
{
    const char *v = getenv("READY_DISPLAY_REFLEX");
    return reflex_enabled() && !(v && !strcmp(v, "driver"));
}

static direct_reflex *direct_reflex_find(VkSwapchainKHR native)
{
    if (!native) return NULL;
    direct_reflex *r = NULL;
    pthread_mutex_lock(&direct_reflex_lock);
    for (int k = 0; k < 4 && !r; ++k)
        if (direct_reflexes[k] && direct_reflexes[k]->native == native) r = direct_reflexes[k];
    pthread_mutex_unlock(&direct_reflex_lock);
    return r;
}

static void direct_reflex_free(direct_reflex *r)
{
    if (!r) return;
    ready_swapchain *s = r->s;
    device_record *d = s->device;
    drain_latency_calls(s);
    if (s->worker) {
        dispatch_sync((__bridge dispatch_queue_t)s->worker, ^{});
        CFBridgingRelease(s->worker);
        s->worker = NULL;
    }
    for (uint32_t i = 0; i < MAX_IMAGES; ++i) {
        if (r->fence[i]) {
            if (r->used[i]) (void)d->WaitForFences(d->device, 1, &r->fence[i], VK_TRUE, UINT64_C(1000000000));
            d->DestroyFence(d->device, r->fence[i], NULL);
        }
        if (r->done[i] && r->DestroySemaphore) r->DestroySemaphore(d->device, r->done[i], NULL);
    }
    if (r->pool) d->DestroyCommandPool(d->device, r->pool, NULL);
    if (s->stream_queries && s->DestroyQueryPool) s->DestroyQueryPool(d->device, s->stream_queries, NULL);
    /* The latency state is kept, as for the layer's swapchains: a sleeping thread may still hold it. */
    atomic_store(&s->lat, NULL);
    free(r);
}

static void direct_reflex_create(device_record *d, VkSwapchainKHR native, uint32_t images)
{
    if (!direct_reflex_wanted() || !native || !d->queue) return;
    direct_reflex *r = calloc(1, sizeof(*r));
    ready_swapchain *s = calloc(1, sizeof(*s));
    if (!r || !s) { free(r); free(s); return; }
    r->native = native;
    r->s = s;
    s->device = d; /* magic stays 0: the shadow is never an application handle */
    s->native = native;
    s->count = images < MAX_IMAGES ? images : MAX_IMAGES;
    r->CreateSemaphore = (PFN_vkCreateSemaphore)d->GetDeviceProcAddr(d->device, "vkCreateSemaphore");
    r->DestroySemaphore = (PFN_vkDestroySemaphore)d->GetDeviceProcAddr(d->device, "vkDestroySemaphore");
    stream_timer_setup(s, d->queue_family);
    const VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                          .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = d->queue_family};
    bool ok = s->stream_queries && r->CreateSemaphore && r->DestroySemaphore &&
              d->CreateCommandPool(d->device, &pool, NULL, &r->pool) == VK_SUCCESS;
    if (ok) {
        const VkCommandBufferAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = r->pool,
                                                   .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = MAX_IMAGES};
        ok = d->AllocateCommandBuffers(d->device, &alloc, r->cmd) == VK_SUCCESS;
        for (uint32_t i = 0; ok && i < MAX_IMAGES; ++i) {
            const VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            const VkSemaphoreCreateInfo sem = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            ok = d->CreateFence(d->device, &fence, NULL, &r->fence[i]) == VK_SUCCESS &&
                 r->CreateSemaphore(d->device, &sem, NULL, &r->done[i]) == VK_SUCCESS;
        }
    }
    if (ok) s->worker = (__bridge_retained void *)dispatch_queue_create("app.ready.display.reflex", DISPATCH_QUEUE_SERIAL);
    pthread_mutex_lock(&direct_reflex_lock);
    int slot = -1;
    for (int k = 0; k < 4 && ok; ++k) if (!direct_reflexes[k]) { slot = k; break; }
    if (slot >= 0) direct_reflexes[slot] = r;
    pthread_mutex_unlock(&direct_reflex_lock);
    fprintf(stderr, "READY_PRESENT display reflex=layer images=%u ok=%d\n", s->count, slot >= 0);
    if (slot < 0) direct_reflex_free(r);
}

static void direct_reflex_destroy(VkSwapchainKHR native)
{
    direct_reflex *r = NULL;
    pthread_mutex_lock(&direct_reflex_lock);
    for (int k = 0; k < 4 && native; ++k)
        if (direct_reflexes[k] && direct_reflexes[k]->native == native) { r = direct_reflexes[k]; direct_reflexes[k] = NULL; }
    pthread_mutex_unlock(&direct_reflex_lock);
    direct_reflex_free(r);
}

/* The shadow record when the layer runs Reflex on this driver swapchain; NULL otherwise. */
static ready_swapchain *direct_reflex_swapchain(VkSwapchainKHR native)
{
    direct_reflex *r = direct_reflex_find(native);
    return r ? r->s : NULL;
}

/* Present on the layer's queue (queue_lock held) after the timestamp submission; falls back to
 * the plain present when the frame is not tracked. */
static VkResult direct_reflex_present(direct_reflex *r, PFN_vkQueuePresentKHR native, VkQueue queue, const VkPresentInfoKHR *info)
{
    ready_swapchain *s = r->s;
    device_record *d = s->device;
    const uint32_t i = info->pImageIndices[0];
    uint64_t id = 0;
    if (info->swapchainCount == 1 && i < MAX_IMAGES && (atomic_load(&s->lat) || latency_report_s() > 0 || low_latency_setting()))
        id = lat_present(s, present_id_for(info, 0), now_ns(), i);
    if (!id) return native(queue, info);
    if (r->used[i]) {
        if (d->WaitForFences(d->device, 1, &r->fence[i], VK_TRUE, UINT64_C(1000000000)) != VK_SUCCESS) return native(queue, info);
        r->used[i] = false;
    }
    (void)d->ResetFences(d->device, 1, &r->fence[i]);
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VkResult result = d->ResetCommandBuffer(r->cmd[i], 0);
    if (result == VK_SUCCESS) result = d->BeginCommandBuffer(r->cmd[i], &begin);
    if (result != VK_SUCCESS) return native(queue, info);
    s->CmdResetQueryPool(r->cmd[i], s->stream_queries, 2 * i, 2);
    s->CmdWriteTimestamp(r->cmd[i], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s->stream_queries, 2 * i);
    s->CmdWriteTimestamp(r->cmd[i], VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s->stream_queries, 2 * i + 1);
    if (d->EndCommandBuffer(r->cmd[i]) != VK_SUCCESS) return native(queue, info);
    VkPipelineStageFlags stages[16];
    const uint32_t waits = info->waitSemaphoreCount < 16 ? info->waitSemaphoreCount : 16;
    for (uint32_t k = 0; k < waits; ++k) stages[k] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = waits,
                                 .pWaitSemaphores = info->pWaitSemaphores, .pWaitDstStageMask = stages,
                                 .commandBufferCount = 1, .pCommandBuffers = &r->cmd[i],
                                 .signalSemaphoreCount = 1, .pSignalSemaphores = &r->done[i]};
    if (d->QueueSubmit(queue, 1, &submit, r->fence[i]) != VK_SUCCESS) return native(queue, info);
    r->used[i] = true;
    VkPresentInfoKHR forward = *info;
    forward.waitSemaphoreCount = 1;
    forward.pWaitSemaphores = &r->done[i];
    result = native(queue, &forward);
    VkFence fence = r->fence[i];
    dispatch_async((__bridge dispatch_queue_t)s->worker, ^{
        if (d->WaitForFences(d->device, 1, &fence, VK_TRUE, UINT64_C(1000000000)) != VK_SUCCESS) return;
        uint64_t game_end = 0, stamp_end = 0;
        if (!lat_encode_times(s, i, &game_end, &stamp_end)) game_end = stamp_end = now_ns();
        lat_gpu_done(s, id, game_end, stamp_end);
        lat_shown(s, id, stamp_end);
        latency_state *state = atomic_load(&s->lat);
        if (state) lat_on_screen(state, id, stamp_end); /* handed to the driver's present */
    });
    return result;
}

/* The driver's own swapchain with the driver's Reflex: VK_NV_low_latency2 ties submissions
 * (VkLatencySubmissionPresentIdNV) and markers to a present through VkPresentIdKHR. vkd3d-proton
 * gives a present id only when it paces with present wait (FIFO). NVIDIA's driver pairs each frame
 * with the next one's GPU work (RTX 3090, Cyberpunk, vsync off, 2026-12-10: reported GPU
 * start of frame N = real start of N+1, sleeps too long, GPU 85 % busy). The frame's id is the
 * application's OUT_OF_BAND_PRESENT_START marker, set right before its present; it is added as
 * the present's id when the application gives none. Opt-in, READY_DISPLAY_PRESENT_ID=1: with the ids
 * the driver still paired frame N with N+1's GPU start (same run, same numbers), so it is not the cause. */
static struct { _Atomic(VkSwapchainKHR) swapchain; _Atomic uint64_t marker_id, last_id; _Atomic bool app_ids, oob; } driver_frame_ids[4];
/* The driver's own Reflex runs on the monitor's swapchain (READY_DISPLAY_REFLEX=driver). */
static bool driver_reflex_mode(void)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("READY_DISPLAY_REFLEX"); on = v && !strcmp(v, "driver"); }
    return on;
}
static bool driver_present_id_wanted(void)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("READY_DISPLAY_PRESENT_ID"); on = v ? v[0] == '1' : driver_reflex_mode(); }
    return on;
}
static int driver_frame_slot(VkSwapchainKHR swapchain, bool create)
{
    for (int k = 0; k < 4; ++k) if (atomic_load(&driver_frame_ids[k].swapchain) == swapchain) return k;
    if (!create) return -1;
    for (int k = 0; k < 4; ++k) {
        VkSwapchainKHR none = VK_NULL_HANDLE;
        if (atomic_compare_exchange_strong(&driver_frame_ids[k].swapchain, &none, swapchain)) {
            atomic_store(&driver_frame_ids[k].marker_id, 0);
            atomic_store(&driver_frame_ids[k].last_id, 0);
            atomic_store(&driver_frame_ids[k].app_ids, false);
            atomic_store(&driver_frame_ids[k].oob, false);
            return k;
        }
    }
    return -1;
}
static void driver_frame_marker(VkSwapchainKHR swapchain, const VkSetLatencyMarkerInfoNV *info)
{
    if (!info || !info->presentID || !driver_present_id_wanted()) return;
    if (info->marker != VK_LATENCY_MARKER_OUT_OF_BAND_PRESENT_START_NV && info->marker != VK_LATENCY_MARKER_PRESENT_START_NV) return;
    const int k = driver_frame_slot(swapchain, true);
    if (k < 0) return;
    /* The out-of-band marker (vkd3d-proton, on its present thread right before the present) is
     * exact; once seen, the game's own PRESENT_START (its thread, possibly a frame ahead) is not used. */
    if (info->marker == VK_LATENCY_MARKER_OUT_OF_BAND_PRESENT_START_NV) {
        atomic_store(&driver_frame_ids[k].oob, true);
        atomic_store(&driver_frame_ids[k].marker_id, info->presentID);
    } else if (!atomic_load(&driver_frame_ids[k].oob) && atomic_load(&driver_frame_ids[k].marker_id) < info->presentID) {
        atomic_store(&driver_frame_ids[k].marker_id, info->presentID);
    }
}
static void driver_frame_forget(VkSwapchainKHR swapchain)
{
    const int k = driver_frame_slot(swapchain, false);
    if (k >= 0) atomic_store(&driver_frame_ids[k].swapchain, VK_NULL_HANDLE);
}
/* The present with the frame's id added when it has none; returns info itself otherwise. */
static const VkPresentInfoKHR *driver_frame_present(const VkPresentInfoKHR *info, VkPresentInfoKHR *copy, VkPresentIdKHR *id_info,
                                                    uint64_t *id)
{
    if (!info || info->swapchainCount != 1 || !driver_present_id_wanted()) return info;
    const int k = driver_frame_slot(info->pSwapchains[0], false);
    if (k < 0) return info;
    for (const VkBaseInStructure *b = info->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_PRESENT_ID_KHR || b->sType == VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR) {
            atomic_store(&driver_frame_ids[k].app_ids, true);
            return info;
        }
    if (atomic_load(&driver_frame_ids[k].app_ids)) return info; /* ids are the application's: never mix */
    const uint64_t frame = atomic_load(&driver_frame_ids[k].marker_id);
    if (!frame || frame <= atomic_load(&driver_frame_ids[k].last_id)) return info;
    atomic_store(&driver_frame_ids[k].last_id, frame);
    *id = frame;
    *id_info = (VkPresentIdKHR){.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .pNext = info->pNext, .swapchainCount = 1, .pPresentIds = id};
    *copy = *info;
    copy->pNext = id_info;
    static atomic_bool said;
    if (!atomic_exchange(&said, true)) fprintf(stderr, "READY_PRESENT driver present id from latency markers first=%llu\n", (unsigned long long)frame);
    return copy;
}

/* READY_LATENCY on the driver's own swapchain (direct monitor output: the driver's Reflex): its
 * VK_NV_low_latency2 timings, read once a second, as READY_LATENCY_DRIVER medians/p90 per
 * interval, to compare with the layer's own Reflex (READY_LATENCY sim_to_gpu_end). */
static void driver_latency_sample(VkDevice device, VkSwapchainKHR swapchain)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t last_call, last_print, last_id;
    static float sim_gpu[LAT_STATS], submit_gpu[LAT_STATS], gpu_render[LAT_STATS];
    static uint32_t n;
    static PFN_vkGetLatencyTimingsNV fn;
    static bool looked;
    const uint64_t now = now_ns();
    pthread_mutex_lock(&lock);
    if (now - last_call < UINT64_C(1000000000)) { pthread_mutex_unlock(&lock); return; }
    last_call = now;
    if (!last_print) last_print = now;
    if (!looked) { looked = true; fn = (PFN_vkGetLatencyTimingsNV)dtrace_next(device, "vkGetLatencyTimingsNV"); }
    if (fn) {
        static VkLatencyTimingsFrameReportNV reports[64];
        for (int k = 0; k < 64; ++k) { reports[k].sType = VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV; reports[k].pNext = NULL; }
        VkGetLatencyMarkerInfoNV info = {.sType = VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV, .timingCount = 64, .pTimings = reports};
        fn(device, swapchain, &info);
        for (uint32_t k = 0; k < info.timingCount && k < 64; ++k) {
            const VkLatencyTimingsFrameReportNV *r = &reports[k];
            if (r->presentID <= last_id || !r->simStartTimeUs || !r->gpuRenderEndTimeUs || r->gpuRenderEndTimeUs < r->simStartTimeUs) continue;
            last_id = r->presentID;
            {   /* READY_LATENCY_DRIVER_RAW=<start s>:<seconds>: every frame, µs from its simulation start. */
                static double raw_from = -1, raw_len;
                if (diag_window("READY_LATENCY_DRIVER_RAW", &raw_from, &raw_len)) {
                    const int64_t b = (int64_t)r->simStartTimeUs;
#define RD(x) (r->x ? (long long)((int64_t)r->x - b) : -1LL)
                    fprintf(stderr, "READY_LATD id=%llu sim0=%llu sim1=%lld sub0=%lld sub1=%lld pres0=%lld pres1=%lld drv0=%lld drv1=%lld "
                            "osq0=%lld osq1=%lld gpu0=%lld gpu1=%lld input=%lld\n", (unsigned long long)r->presentID,
                            (unsigned long long)r->simStartTimeUs, RD(simEndTimeUs), RD(renderSubmitStartTimeUs), RD(renderSubmitEndTimeUs),
                            RD(presentStartTimeUs), RD(presentEndTimeUs), RD(driverStartTimeUs), RD(driverEndTimeUs),
                            RD(osRenderQueueStartTimeUs), RD(osRenderQueueEndTimeUs), RD(gpuRenderStartTimeUs), RD(gpuRenderEndTimeUs),
                            RD(inputSampleTimeUs));
#undef RD
                }
            }
            if (n < LAT_STATS) {
                sim_gpu[n] = (float)(r->gpuRenderEndTimeUs - r->simStartTimeUs) / 1000.0f;
                submit_gpu[n] = r->gpuRenderStartTimeUs >= r->renderSubmitStartTimeUs && r->renderSubmitStartTimeUs
                                    ? (float)(r->gpuRenderStartTimeUs - r->renderSubmitStartTimeUs) / 1000.0f : -1.0f;
                gpu_render[n] = r->gpuRenderEndTimeUs >= r->gpuRenderStartTimeUs && r->gpuRenderStartTimeUs
                                    ? (float)(r->gpuRenderEndTimeUs - r->gpuRenderStartTimeUs) / 1000.0f : -1.0f;
                ++n;
            }
        }
    }
    if ((double)(now - last_print) >= latency_report_s() * 1e9) {
        float *sets[3] = {sim_gpu, submit_gpu, gpu_render};
        static const char *names[3] = {"sim_to_gpu_end", "submit_to_gpu_start", "gpu_render"};
        char text[512];
        int used = snprintf(text, sizeof(text), "READY_LATENCY_DRIVER frames=%u available=%d", n, fn != NULL);
        for (int k = 0; k < 3; ++k) {
            float v[LAT_STATS];
            uint32_t m = 0;
            for (uint32_t j = 0; j < n; ++j) if (sets[k][j] >= 0) v[m++] = sets[k][j];
            if (!m) continue;
            qsort(v, m, sizeof(float), lat_cmp);
            used += snprintf(text + used, sizeof(text) - used, " %s=%.1f/%.1f", names[k], v[m / 2], v[(m * 9) / 10]);
        }
        fprintf(stderr, "%s (ms median/p90)\n", text);
        n = 0;
        last_print = now;
    }
    pthread_mutex_unlock(&lock);
}

/* The swapchain's mode, or the one the application chose for this present. */
static VkPresentModeKHR present_mode_for(const ready_swapchain *s, const VkPresentInfoKHR *info, uint32_t n)
{
    for (const VkBaseInStructure *next = info->pNext; next; next = next->pNext)
        if (next->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_KHR) {
            const VkSwapchainPresentModeInfoKHR *modes = (const VkSwapchainPresentModeInfoKHR *)next;
            if (modes->pPresentModes && n < modes->swapchainCount) return effective_mode(s->policy, modes->pPresentModes[n]);
        }
    return s->mode;
}

static VKAPI_ATTR VkResult VKAPI_CALL queue_present(VkQueue queue, const VkPresentInfoKHR *info)
{
    { static atomic_bool reported; x18_mode_check("vkQueuePresentKHR", &reported); }
    if (!atomic_load(&diag_base_ns)) { uint64_t zero = 0; atomic_compare_exchange_strong(&diag_base_ns, &zero, now_ns()); }
    if (subtrace_on()) fprintf(stderr, "READY_PRESENTT t=%llu tid=%llu\n", (unsigned long long)(now_ns() / 1000), (unsigned long long)dtrace_tid());
    /* Ready's frame counters: the game's own present cadence. */
    ready_swapchain *first = info && info->swapchainCount ? swapchain_from(info->pSwapchains[0]) : NULL;
    ReadyTelemetryShared *telemetry = first ? first->counters : ready_telemetry_shared();
    if (telemetry) ready_telemetry_record_frame(telemetry, now_ns());
    if (first && telemetry && (first->frame_clock || __atomic_load_n(&telemetry->gpu_frame_enabled, __ATOMIC_ACQUIRE))) {
        device_record *d = first->device;
        // Only stamp a verified graphics queue. Other presentation queues
        // cannot be assumed to share the command pool's queue family.
        if (d->queue_family != UINT32_MAX) {
            VkQueue graphics = VK_NULL_HANDLE;
            d->GetDeviceQueue(d->device, d->queue_family, 0, &graphics);
            if (queue == graphics) {
                pthread_mutex_lock(&d->queue_lock);
                ready_gpu_frame_mark(&first->frame_clock, telemetry, d->instance, d->physical,
                                     d->device, d->queue_family, queue, next.next_instance, d->GetDeviceProcAddr);
                pthread_mutex_unlock(&d->queue_lock);
            }
        }
    }
    /* The application's queue is left alone: copies use the private one. */
    if (info && info->swapchainCount && !first) {
        static PFN_vkQueuePresentKHR native;
        if (!native) {
            pthread_mutex_lock(&lock);
            for (device_record *r = devices; r && !native; r = r->next)
                native = (PFN_vkQueuePresentKHR)r->GetDeviceProcAddr(r->device, "vkQueuePresentKHR");
            pthread_mutex_unlock(&lock);
        }
        if (!native) return VK_ERROR_SURFACE_LOST_KHR;
        gputime_frame();
        atomic_store(&al_driver_presents, true);
        device_record *direct = atomic_load(&display_direct_device);
        direct_reflex *shadow = direct ? direct_reflex_find(info->pSwapchains[0]) : NULL;
        if (latency_report_s() > 0 && !shadow) {
            device_record *owner = direct ? direct : devices;
            if (owner) driver_latency_sample(owner->device, info->pSwapchains[0]);
        }
        VkPresentInfoKHR with_id_copy;
        VkPresentIdKHR with_id_info;
        uint64_t with_id = 0;
        if (!shadow) info = driver_frame_present(info, &with_id_copy, &with_id_info, &with_id);
        if (direct) {
            pthread_mutex_lock(&direct->queue_lock);
            VkSemaphore layers_done = VK_NULL_HANDLE;
            VkPresentInfoKHR painted;
            VkResult result = ready_native_present_layers_submit(native_layers_for(direct, info), direct->queue,
                                                               info, &layers_done);
            if (layers_done) {
                painted = *info;
                painted.waitSemaphoreCount = 1;
                painted.pWaitSemaphores = &layers_done;
                info = &painted;
            }
            if (result == VK_SUCCESS) {
                result = shadow && shadow->s->worker ? direct_reflex_present(shadow, native, direct->queue, info)
                                                     : native(direct->queue, info);
            } else if (info->pResults) {
                info->pResults[0] = result;
            }
            pthread_mutex_unlock(&direct->queue_lock);
            if (shadow && result >= VK_SUCCESS) ll_present_return(shadow->s, present_id_for(info, 0));
            return result;
        }
        return native(queue, info);
    }
    VkResult overall = VK_SUCCESS;
    ready_swapchain *paced = NULL;
    for (uint32_t n = 0; n < info->swapchainCount; ++n) {
        ready_swapchain *s = swapchain_from(info->pSwapchains[n]);
        const uint32_t i = info->pImageIndices[n];
        VkResult result = VK_ERROR_SURFACE_LOST_KHR;
        if (s && i < s->count && n == 0) {
            anti_lag_present(s->device, s, queue);
            paced = s;
        }
        if (s && i < s->count) {
            if (!s->async || s->display) s->present_ns[i] = now_ns();
            else {
                /* Do not overwrite an older job's ID, timing or display
                 * mode while it still owns this image's staging memory. */
                dispatch_semaphore_t slot = (__bridge dispatch_semaphore_t)s->image_free[i];
                const dispatch_time_t limit = dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC);
                if (dispatch_semaphore_wait(slot, limit)) return VK_ERROR_DEVICE_LOST;
                const int failed = atomic_load(&s->sticky_error);
                if (failed != VK_SUCCESS) {
                    dispatch_semaphore_signal(slot);
                    return (VkResult)failed;
                }
            }
            const VkResult timing = timing_begin(s, i, info, n);
            if (timing != VK_SUCCESS) {
                if (s->async) dispatch_semaphore_signal((__bridge dispatch_semaphore_t)s->image_free[i]);
                if (info->pResults) info->pResults[n] = timing;
                if (overall == VK_SUCCESS) overall = timing;
                continue;
            }
        }
        if (s && i < s->count && s->port) {
            result = present_port(s, i, n == 0 ? info->waitSemaphoreCount : 0, info->pWaitSemaphores,
                                  present_mode_for(s, info, n), present_id_for(info, n));
        } else if (s && i < s->count && s->display) {
            timing_stage(s, i, VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT | VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT);
            timing_wait_target(s, i);
            uint64_t latency_id = 0;
            if (atomic_load(&s->lat) || latency_report_s() > 0 || low_latency_setting())
                latency_id = lat_present(s, present_id_for(info, n), now_ns(), i);
            atomic_fetch_add(&display_guard.presents, 1);
            if (atomic_exchange(&display_guard.remodeset, false)) {
                /* The monitor woke up after the mode was set and did not lock: have the application
                 * recreate its swapchain; the monitor's is then created anew (display_guard.fresh). */
                atomic_store(&display_guard.fresh, true);
                result = VK_ERROR_OUT_OF_DATE_KHR;
                fprintf(stderr, "READY_PRESENT display: swapchain reported out of date for a fresh mode set\n");
            } else
            result = present_display(s, queue, i, n == 0 ? info->waitSemaphoreCount : 0, info->pWaitSemaphores, latency_id);
            timing_shown(s, i, result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR);
            /* Handed to the monitor's swapchain (or failed): the id is done either way. */
            present_complete(s, present_id_for(info, n));
        } else if (s && i < s->count && s->async) {
            s->image_present_id[i] = present_id_for(info, n);
            s->image_mode[i] = present_mode_for(s, info, n);
            if (present_trace())
                fprintf(stderr, "READY_PTRACE present swapchain=%p image=%u id=%llu waits=%u\n", (void *)s, i,
                        (unsigned long long)s->image_present_id[i], n == 0 ? info->waitSemaphoreCount : 0);
            result = present_async(s, i, n == 0 ? info->waitSemaphoreCount : 0, info->pWaitSemaphores,
                                   present_fence_for(info, n));
        } else if (s && i < s->count) {
            device_record *d = s->device;
            const uint64_t started = now_ns();
            uint64_t submitted = 0;
            bool encode = false;
            result = submit_stream(s, i, n ? 0 : info->waitSemaphoreCount,
                                   info->pWaitSemaphores, false, &encode, &submitted);
            /* Short blocking waits, checking the fence directly in between:
             * tells a GPU that never finishes from a wake-up that never comes. */
            unsigned slices = 0, seen_by_status = 0;
            while (result == VK_SUCCESS) {
                result = d->WaitForFences(d->device, 1, &s->fences[i], VK_TRUE, UINT64_C(100000000));
                if (result != VK_TIMEOUT) break;
                if (d->GetFenceStatus(d->device, s->fences[i]) == VK_SUCCESS) { ++seen_by_status; result = VK_SUCCESS; break; }
                if (++slices >= 50) break;
                result = VK_SUCCESS;
            }
            if (slices >= 50) {
                result = VK_TIMEOUT;
                if (getenv("READY_PRESENT_TRACE")) ready_vulkan_present_dump_threads();
            }
            if (seen_by_status || slices)
                fprintf(stderr, "READY_PRESENT wait_slices=%u completed_by_status=%u\n", slices, seen_by_status);
            if (result != VK_SUCCESS || getenv("READY_PRESENT_TRACE"))
                fprintf(stderr, "READY_PRESENT frame=%llu image=%u encode=%d wait=%d pyrowave_queue_locks=%llu\n",
                        (unsigned long long)atomic_load(&stat_presented), i, encode, result,
                        (unsigned long long)atomic_load(&pyrowave_queue_locks));
            const uint64_t gpu_done = now_ns();
            atomic_fetch_add(&stat_copy_ns, gpu_done - started);
            if (result == VK_SUCCESS) {
                timing_stage(s, i, VK_PRESENT_STAGE_QUEUE_OPERATIONS_END_BIT_EXT | VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT);
                timing_wait_target(s, i);
            }
            bool shown = false;
            if (result == VK_SUCCESS) {
                const bool sync = present_mode_syncs(s, present_mode_for(s, info, n));
                if (encode) {
                    gputime_encode_done(i);
                    @autoreleasepool {
                        shown = show_pyrowave(s, i, submitted, gpu_done, 0, sync);
                    }
                } else {
                    const uint64_t display_start = now_ns();
                    ReadyDrawableSample *sample = s->counterLease ? [ReadyDrawableSample new] : nil;
                    display(s, i, sample, sync);
                    shown = true;
                    atomic_fetch_add(&stat_presented, 1);
                    stream_frame(sample, s, i, (ReadyStreamTiming){
                        .submit = submitted, .fence = gpu_done, .decoded = display_start});
                }
            }
            timing_shown(s, i, shown);
            present_complete(s, present_id_for(info, n));
        }
        /* Signaled whatever the present's outcome (out of date, surface lost):
         * the fence only says the application's resources are free. */
        if (s && result != VK_ERROR_DEVICE_LOST && !(i < s->count && s->mailbox_wait[i]))
            signal_present_fence(s, present_fence_for(info, n));
        if (result != VK_SUCCESS) {
            static _Atomic uint32_t reported;
            if (atomic_fetch_add(&reported, 1) < 40)
                fprintf(stderr, "READY_PRESENT layer present result=%d swapchain=%p image=%u display=%d async=%d timing=%u/%u\n", result,
                        (void *)s, i, s ? s->display : -1, s ? s->async : -1, s ? s->timing_count : 0, s ? s->timing_capacity : 0);
        }
        if (info->pResults) info->pResults[n] = result;
        if (result != VK_SUCCESS && overall == VK_SUCCESS) overall = result;
    }
    if (paced && overall >= VK_SUCCESS) ll_present_return(paced, present_id_for(info, 0));
    return overall;
}

/* ---------------------------------------------------------------- resolvers */
/* ------------------------------------------------------------- memory stats
 * READY_PRESENT_MEMSTATS=1: where the application's memory goes, per Vulkan
 * memory type of the native driver (VRAM, BAR1-visible VRAM, system RAM). */
#define MEMSTAT_SLOTS 65536u
static struct { uint64_t handle; uint64_t bytes; uint32_t type; bool mapped; } memstat_table[MEMSTAT_SLOTS];
static pthread_mutex_t memstat_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t memstat_live[VK_MAX_MEMORY_TYPES], memstat_peak[VK_MAX_MEMORY_TYPES],
                memstat_count[VK_MAX_MEMORY_TYPES], memstat_mapped[VK_MAX_MEMORY_TYPES],
                memstat_allocs_total[VK_MAX_MEMORY_TYPES], memstat_failed[VK_MAX_MEMORY_TYPES];
/* A copy of the first device's memory properties, not the device record:
 * the application destroys that device (vkd3d-proton creates a probe device
 * first) while the periodic report keeps running; reading the freed record
 * once walked memstat_* far out of bounds and crashed the game. */
static VkPhysicalDeviceMemoryProperties memstat_memory;
static bool memstat_started;

static bool memstats_enabled(void)
{
    const char *value = getenv("READY_PRESENT_MEMSTATS");
    return value && value[0] == '1';
}

static uint32_t memstat_slot(uint64_t handle)
{
    uint32_t slot = (uint32_t)((handle * UINT64_C(0x9E3779B97F4A7C15)) >> 48) % MEMSTAT_SLOTS;
    for (uint32_t probe = 0; probe < MEMSTAT_SLOTS; ++probe, slot = (slot + 1) % MEMSTAT_SLOTS)
        if (memstat_table[slot].handle == handle || memstat_table[slot].handle == 0) return slot;
    return UINT32_MAX;
}

static void memstat_flags(VkMemoryPropertyFlags flags, char *text, size_t size)
{
    snprintf(text, size, "%s%s%s%s%s", flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "DEVICE_LOCAL " : "",
             flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "HOST_VISIBLE " : "",
             flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? "HOST_COHERENT " : "",
             flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "HOST_CACHED " : "",
             flags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT ? "LAZY " : "");
}

static void memstat_report(const char *when)
{
    if (!memstat_started) return;
    const VkPhysicalDeviceMemoryProperties *memory = &memstat_memory;
    const uint32_t types = memory->memoryTypeCount < VK_MAX_MEMORY_TYPES ? memory->memoryTypeCount : VK_MAX_MEMORY_TYPES;
    pthread_mutex_lock(&memstat_lock);
    for (uint32_t t = 0; t < types; ++t) {
        if (!memstat_allocs_total[t] && !memstat_failed[t]) continue;
        char flags[96];
        memstat_flags(memory->memoryTypes[t].propertyFlags, flags, sizeof(flags));
        fprintf(stderr, "READY_MEMSTAT %s type=%u heap=%u live_mib=%.1f peak_mib=%.1f live_allocs=%llu "
                "allocs_total=%llu mapped_mib=%.1f failed=%llu flags=%s\n", when, t,
                memory->memoryTypes[t].heapIndex, memstat_live[t] / 1048576.0, memstat_peak[t] / 1048576.0,
                (unsigned long long)memstat_count[t], (unsigned long long)memstat_allocs_total[t],
                memstat_mapped[t] / 1048576.0, (unsigned long long)memstat_failed[t], flags);
    }
    pthread_mutex_unlock(&memstat_lock);
}

static void memstat_start(device_record *d)
{
    if (!memstats_enabled() || memstat_started) return;
    memstat_memory = d->memory;
    memstat_started = true;
    for (uint32_t h = 0; h < d->memory.memoryHeapCount; ++h)
        fprintf(stderr, "READY_MEMSTAT heap=%u size_mib=%.0f device_local=%d\n", h,
                d->memory.memoryHeaps[h].size / 1048576.0,
                (d->memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0);
    for (uint32_t t = 0; t < d->memory.memoryTypeCount; ++t) {
        char flags[96];
        memstat_flags(d->memory.memoryTypes[t].propertyFlags, flags, sizeof(flags));
        fprintf(stderr, "READY_MEMSTAT type=%u heap=%u flags=%s\n", t, d->memory.memoryTypes[t].heapIndex, flags);
    }
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                                     dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), 5 * NSEC_PER_SEC,
                              NSEC_PER_SEC / 2);
    dispatch_source_set_event_handler(timer, ^{ memstat_report("periodic"); });
    dispatch_resume(timer);
    (void)CFBridgingRetain(timer); /* lives for the process */
}

static VKAPI_ATTR VkResult VKAPI_CALL allocate_memory(VkDevice device, const VkMemoryAllocateInfo *info,
                                                       const VkAllocationCallbacks *allocator, VkDeviceMemory *memory)
{
    device_record *d = find_device(device);
    if (!d) return VK_ERROR_DEVICE_LOST;
    const VkResult result = d->AllocateMemory(device, info, allocator, memory);
    const uint32_t type = info ? info->memoryTypeIndex : 0;
    if (type >= VK_MAX_MEMORY_TYPES) return result;
    pthread_mutex_lock(&memstat_lock);
    if (result != VK_SUCCESS) {
        ++memstat_failed[type];
        fprintf(stderr, "READY_MEMSTAT alloc_failed type=%u bytes=%llu result=%d\n", type,
                (unsigned long long)info->allocationSize, result);
    } else {
        const uint32_t slot = memstat_slot((uint64_t)*memory);
        if (slot != UINT32_MAX) {
            memstat_table[slot].handle = (uint64_t)*memory;
            memstat_table[slot].bytes = info->allocationSize;
            memstat_table[slot].type = type;
            memstat_table[slot].mapped = false;
        }
        memstat_live[type] += info->allocationSize;
        if (memstat_live[type] > memstat_peak[type]) memstat_peak[type] = memstat_live[type];
        ++memstat_count[type];
        ++memstat_allocs_total[type];
    }
    pthread_mutex_unlock(&memstat_lock);
    return result;
}

static void memstat_forget(uint64_t handle)
{
    const uint32_t slot = memstat_slot(handle);
    if (slot == UINT32_MAX || memstat_table[slot].handle != handle) return;
    const uint32_t type = memstat_table[slot].type;
    memstat_live[type] -= memstat_table[slot].bytes;
    if (memstat_table[slot].mapped) memstat_mapped[type] -= memstat_table[slot].bytes;
    --memstat_count[type];
    /* Re-insert the rest of the probe chain after removal. */
    memstat_table[slot].handle = 0;
    for (uint32_t next_slot = (slot + 1) % MEMSTAT_SLOTS; memstat_table[next_slot].handle;
         next_slot = (next_slot + 1) % MEMSTAT_SLOTS) {
        typeof(memstat_table[0]) entry = memstat_table[next_slot];
        memstat_table[next_slot].handle = 0;
        memstat_table[memstat_slot(entry.handle)] = entry;
    }
}

static VKAPI_ATTR void VKAPI_CALL free_memory(VkDevice device, VkDeviceMemory memory,
                                               const VkAllocationCallbacks *allocator)
{
    device_record *d = find_device(device);
    if (!d) return;
    if (memory) {
        pthread_mutex_lock(&memstat_lock);
        memstat_forget((uint64_t)memory);
        pthread_mutex_unlock(&memstat_lock);
    }
    d->FreeMemory(device, memory, allocator);
}

static VKAPI_ATTR VkResult VKAPI_CALL map_memory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
                                                  VkDeviceSize size, VkMemoryMapFlags flags, void **data)
{
    device_record *d = find_device(device);
    if (!d) return VK_ERROR_DEVICE_LOST;
    const VkResult result = d->MapMemory(device, memory, offset, size, flags, data);
    if (result == VK_SUCCESS) {
        pthread_mutex_lock(&memstat_lock);
        const uint32_t slot = memstat_slot((uint64_t)memory);
        if (slot != UINT32_MAX && memstat_table[slot].handle == (uint64_t)memory && !memstat_table[slot].mapped) {
            memstat_table[slot].mapped = true;
            memstat_mapped[memstat_table[slot].type] += memstat_table[slot].bytes;
        }
        pthread_mutex_unlock(&memstat_lock);
    }
    return result;
}

static VKAPI_ATTR void VKAPI_CALL unmap_memory(VkDevice device, VkDeviceMemory memory)
{
    device_record *d = find_device(device);
    if (!d) return;
    pthread_mutex_lock(&memstat_lock);
    const uint32_t slot = memstat_slot((uint64_t)memory);
    if (slot != UINT32_MAX && memstat_table[slot].handle == (uint64_t)memory && memstat_table[slot].mapped) {
        memstat_table[slot].mapped = false;
        memstat_mapped[memstat_table[slot].type] -= memstat_table[slot].bytes;
    }
    pthread_mutex_unlock(&memstat_lock);
    d->UnmapMemory(device, memory);
}

/* ---------------------------------------------------------------- GPU time */
/* READY_GPUTIME=1: Vulkan timestamps around every application submission on
 * the graphics family and around the PyroWave encode, so the GPU budget per
 * frame splits into game work, our encode, and idle. Every 5 s:
 * READY_GPUTIME frames= busy_pct= game_ms= encode_ms= union_ms= (per frame). */
#define GT_SLOTS 1024u
#define GT_INTERVALS 65536u
enum { GT_FREE, GT_SUBMITTING, GT_SUBMITTED };

/* The query reset runs on the device. Query availability alone can still
 * describe an earlier use of the slot until the new reset has executed. */
typedef struct {
    VkEvent done[2][GT_SLOTS];
    PFN_vkCreateEvent CreateEvent;
    PFN_vkDestroyEvent DestroyEvent;
    PFN_vkCmdSetEvent CmdSetEvent;
    PFN_vkGetEventStatus GetEventStatus;
    PFN_vkResetEvent ResetEvent;
} gt_events;

static struct {
    bool on;
    device_record *d;
    uint32_t family;
    double period_ns;
    VkQueryPool pool;
    VkCommandPool cmdpool;
    VkCommandBuffer begin[GT_SLOTS], end[GT_SLOTS];
    gt_events *events;
    uint8_t state[GT_SLOTS];
    uint32_t next;
    PFN_vkCmdResetQueryPool CmdResetQueryPool;
    PFN_vkCmdWriteTimestamp CmdWriteTimestamp;
    PFN_vkGetQueryPoolResults GetQueryPoolResults;
    PFN_vkQueueSubmit2 QueueSubmit2;
    struct { VkQueue queue; uint32_t family; device_record *d; } queues[64];
    uint32_t queue_count;
    /* Compute-only families get a bank of their own (kind 2 intervals). */
    uint32_t xfamily;                    /* UINT32_MAX: none */
    VkCommandPool xcmdpool;
    VkCommandBuffer xbegin[GT_SLOTS], xend[GT_SLOTS];
    uint8_t xstate[GT_SLOTS];
    uint32_t xnext;
    struct { uint64_t start, end; uint8_t kind; } iv[GT_INTERVALS];
    uint32_t iv_count;
    uint64_t window_start_ns, frames;
    pthread_mutex_t lock;
} gt = {.lock = PTHREAD_MUTEX_INITIALIZER, .xfamily = UINT32_MAX};
#define GT_XBASE (2 * GT_SLOTS + 2 * MAX_IMAGES)

/* READY_GPUTIME_TIMELINE=<start_s>:<seconds> (from the first timed device):
 * one READY_GT_JOB line per timed submission in that window: the queue kind,
 * the thread, the host time around the submit call (microseconds,
 * CLOCK_UPTIME_RAW) and the GPU timestamps around its execution (ticks of
 * period_ns). READY_GT_CAL lines relate the two clocks. */
static struct {
    int parsed;                 /* 0 no, 1 on, -1 off */
    uint64_t from_ns, to_ns;
    uint64_t submit0[2][GT_SLOTS], submit1[2][GT_SLOTS], thread[2][GT_SLOTS];
    bool print[2][GT_SLOTS];
    PFN_vkGetCalibratedTimestampsKHR calibrate;
} gt_tl;
/* Finished submissions for Reflex (reflex_frame_metrics): host time the submit call ended and
 * GPU ticks around its execution. Under gt.lock; rj_count only grows. */
#define RJ_SLOTS 4096u
static struct { uint64_t submit1, gpu0, gpu1; uint8_t compute; } rj[RJ_SLOTS];
static uint64_t rj_count;
static void rj_push(uint64_t submit1, uint64_t gpu0, uint64_t gpu1, bool compute)
{
    if (!submit1) return;
    const uint32_t k = (uint32_t)(rj_count++ % RJ_SLOTS);
    rj[k].submit1 = submit1; rj[k].gpu0 = gpu0; rj[k].gpu1 = gpu1; rj[k].compute = compute;
}
static bool gt_tl_active(uint64_t now) { return gt_tl.parsed == 1 && now >= gt_tl.from_ns && now < gt_tl.to_ns; }

/* READY_GPUTIME=1: the per-window READY_GPUTIME lines. The timing itself also runs, silently,
 * for Reflex's adaptive margin (reflex_adaptive); READY_GPUTIME=0 turns both off. */
static bool gputime_logging(void)
{
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("READY_GPUTIME") && strcmp(getenv("READY_GPUTIME"), "0");
    return enabled;
}
static bool reflex_adaptive(void)
{
    static int on = -1;
    if (on < 0) {
        const char *adaptive = getenv("READY_REFLEX_ADAPTIVE"), *gputime = getenv("READY_GPUTIME");
        /* Opt-in: on Cyberpunk 2077 (RTX 3090) the per-submission measure reported 6-19 ms of GPU
         * idle per frame at 98 % utilisation (vkd3d-proton also orders its queues from the CPU),
         * so the margin climbed to 12 ms and latency got worse (2026-12-10). */
        on = reflex_enabled() && adaptive && !strcmp(adaptive, "1") && !(gputime && !strcmp(gputime, "0"));
    }
    return on;
}
static bool gputime_enabled(void) { return gputime_logging() || reflex_adaptive(); }

static void gt_destroy_events(device_record *d, gt_events *events)
{
    if (!events) return;
    for (unsigned bank = 0; bank < 2; ++bank)
        for (unsigned i = 0; i < GT_SLOTS; ++i)
            if (events->done[bank][i]) events->DestroyEvent(d->device, events->done[bank][i], NULL);
    free(events);
}

static bool gt_record_timers(device_record *d, gt_events *events, bool compute)
{
    VkCommandBuffer *begin = compute ? gt.xbegin : gt.begin, *end = compute ? gt.xend : gt.end;
    const VkEventCreateInfo info = {.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    const VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                         .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT};
    for (uint32_t k = 0; k < GT_SLOTS; ++k) {
        const uint32_t query = (compute ? GT_XBASE : 0) + 2 * k;
        VkEvent event = VK_NULL_HANDLE;
        if (events->CreateEvent(d->device, &info, NULL, &event) != VK_SUCCESS) return false;
        events->done[compute][k] = event;
        if (d->BeginCommandBuffer(begin[k], &bi) != VK_SUCCESS) return false;
        gt.CmdResetQueryPool(begin[k], gt.pool, query, 2);
        gt.CmdWriteTimestamp(begin[k], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, gt.pool, query);
        if (d->EndCommandBuffer(begin[k]) != VK_SUCCESS) return false;
        if (d->BeginCommandBuffer(end[k], &bi) != VK_SUCCESS) return false;
        gt.CmdWriteTimestamp(end[k], VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gt.pool, query + 1);
        events->CmdSetEvent(end[k], event, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        if (d->EndCommandBuffer(end[k]) != VK_SUCCESS) return false;
    }
    return true;
}

static void gputime_start(device_record *d)
{
    if (!gputime_enabled() || gt.on || d->queue_family == UINT32_MAX) return;
    gt.d = d; /* submissions pass through it even if timing cannot start */
    PFN_vkCreateQueryPool create_pool = (PFN_vkCreateQueryPool)d->GetDeviceProcAddr(d->device, "vkCreateQueryPool");
    gt.CmdResetQueryPool = (PFN_vkCmdResetQueryPool)d->GetDeviceProcAddr(d->device, "vkCmdResetQueryPool");
    gt.CmdWriteTimestamp = (PFN_vkCmdWriteTimestamp)d->GetDeviceProcAddr(d->device, "vkCmdWriteTimestamp");
    gt.GetQueryPoolResults = (PFN_vkGetQueryPoolResults)d->GetDeviceProcAddr(d->device, "vkGetQueryPoolResults");
    gt.QueueSubmit2 = (PFN_vkQueueSubmit2)d->GetDeviceProcAddr(d->device, "vkQueueSubmit2");
    if (!gt.QueueSubmit2) gt.QueueSubmit2 = (PFN_vkQueueSubmit2)d->GetDeviceProcAddr(d->device, "vkQueueSubmit2KHR");
    PFN_vkGetPhysicalDeviceProperties properties =
        (PFN_vkGetPhysicalDeviceProperties)next.next_instance(d->instance, "vkGetPhysicalDeviceProperties");
    VkPhysicalDeviceProperties props = {0};
    if (properties) properties(d->physical, &props);
    gt.period_ns = props.limits.timestampPeriod > 0 ? props.limits.timestampPeriod : 1.0;
    if (!create_pool || !gt.CmdResetQueryPool || !gt.CmdWriteTimestamp || !gt.GetQueryPoolResults) return;
    const VkQueryPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                             .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                             .queryCount = 4 * GT_SLOTS + 2 * MAX_IMAGES};
    if (create_pool(d->device, &pool_info, NULL, &gt.pool) != VK_SUCCESS) return;
    const VkCommandPoolCreateInfo cp = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                        .queueFamilyIndex = d->queue_family};
    if (d->CreateCommandPool(d->device, &cp, NULL, &gt.cmdpool) != VK_SUCCESS) return;
    const VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                            .commandPool = gt.cmdpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                            .commandBufferCount = GT_SLOTS};
    if (d->AllocateCommandBuffers(d->device, &ai, gt.begin) != VK_SUCCESS ||
        d->AllocateCommandBuffers(d->device, &ai, gt.end) != VK_SUCCESS) return;
    gt_events *events = calloc(1, sizeof(*events));
    if (!events) return;
    events->CreateEvent = (PFN_vkCreateEvent)d->GetDeviceProcAddr(d->device, "vkCreateEvent");
    events->DestroyEvent = (PFN_vkDestroyEvent)d->GetDeviceProcAddr(d->device, "vkDestroyEvent");
    events->CmdSetEvent = (PFN_vkCmdSetEvent)d->GetDeviceProcAddr(d->device, "vkCmdSetEvent");
    events->GetEventStatus = (PFN_vkGetEventStatus)d->GetDeviceProcAddr(d->device, "vkGetEventStatus");
    events->ResetEvent = (PFN_vkResetEvent)d->GetDeviceProcAddr(d->device, "vkResetEvent");
    if (!events->CreateEvent || !events->DestroyEvent || !events->CmdSetEvent ||
        !events->GetEventStatus || !events->ResetEvent || !gt_record_timers(d, events, false)) {
        gt_destroy_events(d, events);
        return;
    }
    gt.events = events;
    /* A compute-only family (async compute): time its submissions too. */
    gt.xfamily = UINT32_MAX;
    {
        PFN_vkGetPhysicalDeviceQueueFamilyProperties families =
            (PFN_vkGetPhysicalDeviceQueueFamilyProperties)next.next_instance(d->instance, "vkGetPhysicalDeviceQueueFamilyProperties");
        VkQueueFamilyProperties fp[16];
        uint32_t fcount = 16;
        if (families) families(d->physical, &fcount, fp); else fcount = 0;
        for (uint32_t f = 0; f < fcount && f < 16; ++f) {
            if (f == d->queue_family || !(fp[f].queueFlags & VK_QUEUE_COMPUTE_BIT) || (fp[f].queueFlags & VK_QUEUE_GRAPHICS_BIT) ||
                !fp[f].timestampValidBits) continue;
            const VkCommandPoolCreateInfo xcp = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = f};
            if (d->CreateCommandPool(d->device, &xcp, NULL, &gt.xcmdpool) != VK_SUCCESS) break;
            const VkCommandBufferAllocateInfo xai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                     .commandPool = gt.xcmdpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                                     .commandBufferCount = GT_SLOTS};
            if (d->AllocateCommandBuffers(d->device, &xai, gt.xbegin) != VK_SUCCESS ||
                d->AllocateCommandBuffers(d->device, &xai, gt.xend) != VK_SUCCESS) break;
            if (!gt_record_timers(d, events, true)) break;
            gt.xfamily = f;
            break;
        }
    }
    gt.d = d;
    gt.family = d->queue_family;
    gt.window_start_ns = now_ns();
    if (!gt_tl.parsed) {
        const char *spec = getenv("READY_GPUTIME_TIMELINE");
        const char *colon = spec ? strchr(spec, ':') : NULL;
        gt_tl.parsed = -1;
        if (colon && atof(colon + 1) > 0) {
            gt_tl.from_ns = gt.window_start_ns + (uint64_t)(atof(spec) * 1e9);
            gt_tl.to_ns = gt_tl.from_ns + (uint64_t)(atof(colon + 1) * 1e9);
            gt_tl.parsed = 1;
            fprintf(stderr, "READY_GT_TL from_us=%llu to_us=%llu period_ns=%.6f\n", (unsigned long long)(gt_tl.from_ns / 1000),
                    (unsigned long long)(gt_tl.to_ns / 1000), gt.period_ns);
        }
    }
    if (gt_tl.parsed == 1) {
        gt_tl.calibrate = (PFN_vkGetCalibratedTimestampsKHR)d->GetDeviceProcAddr(d->device, "vkGetCalibratedTimestampsKHR");
        if (!gt_tl.calibrate)
            gt_tl.calibrate = (PFN_vkGetCalibratedTimestampsKHR)d->GetDeviceProcAddr(d->device, "vkGetCalibratedTimestampsEXT");
    }
    gt.on = true;
    fprintf(stderr, "READY_GPUTIME on family=%u compute_family=%d period_ns=%.3f submit2=%d logging=%d reflex=%d\n", gt.family,
            gt.xfamily == UINT32_MAX ? -1 : (int)gt.xfamily, gt.period_ns, gt.QueueSubmit2 != NULL, gputime_logging(), reflex_adaptive());
    gp_start(d);
}

static void gt_add(uint64_t start, uint64_t end, uint8_t kind)
{
    if (end <= start || gt.iv_count >= GT_INTERVALS) return;
    gt.iv[gt.iv_count].start = start;
    gt.iv[gt.iv_count].end = end;
    gt.iv[gt.iv_count].kind = kind;
    ++gt.iv_count;
}

/* Under gt.lock. A completion event belongs to exactly one submission,
 * including when the same query pair is reused on another queue. */
static void gt_collect(void)
{
    gt_events *events = gt.events;
    if (!events) return;
    for (unsigned bank = 0; bank < 2; ++bank) {
        uint8_t *state = bank ? gt.xstate : gt.state;
        for (uint32_t k = 0; k < GT_SLOTS; ++k) {
            if (state[k] != GT_SUBMITTED) continue;
            const VkEvent done = events->done[bank][k];
            if (events->GetEventStatus(gt.d->device, done) != VK_EVENT_SET) continue;
            const uint32_t query = (bank ? GT_XBASE : 0) + 2 * k;
            uint64_t v[4] = {0};
            if (gt.GetQueryPoolResults(gt.d->device, gt.pool, query, 2, sizeof(v), v, 2 * sizeof(uint64_t),
                                       VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) != VK_SUCCESS ||
                !v[1] || !v[3]) continue;
            if (events->ResetEvent(gt.d->device, done) != VK_SUCCESS) continue;
            gt_add(v[0], v[2], bank ? 2 : 0);
            if (gt_tl.submit0[bank][k]) {
                if (gt_tl.print[bank][k])
                    fprintf(stderr, "READY_GT_JOB q=%s slot=%u tid=%llx sub0=%llu sub1=%llu gpu0=%llu gpu1=%llu\n",
                            bank ? "compute" : "gfx", k, (unsigned long long)gt_tl.thread[bank][k],
                            (unsigned long long)(gt_tl.submit0[bank][k] / 1000),
                            (unsigned long long)(gt_tl.submit1[bank][k] / 1000),
                            (unsigned long long)v[0], (unsigned long long)v[2]);
                if (reflex_adaptive()) rj_push(gt_tl.submit1[bank][k], v[0], v[2], bank != 0);
                gt_tl.submit0[bank][k] = 0;
            }
            state[k] = GT_FREE;
        }
    }
}

static int gt_cmp(const void *a, const void *b)
{
    const uint64_t x = ((const uint64_t *)a)[0], y = ((const uint64_t *)b)[0];
    return x < y ? -1 : x > y;
}

/* Idle gaps between merged busy intervals of the last gt_union call:
 * buckets <0.1, <0.5, <1, <2, <5, <10, <20, >=20 ms (count and total ms). */
static const double gt_gap_edges[7] = {0.1, 0.5, 1, 2, 5, 10, 20};
static uint32_t gt_gap_count[8];
static double gt_gap_ms[8];
static void gt_gap(double ns)
{
    const double ms = ns / 1e6;
    unsigned b = 0;
    while (b < 7 && ms >= gt_gap_edges[b]) ++b;
    ++gt_gap_count[b];
    gt_gap_ms[b] += ms;
}
static double gt_union(uint8_t kind_mask, uint64_t *first, uint64_t *last)
{
    memset(gt_gap_count, 0, sizeof(gt_gap_count));
    memset(gt_gap_ms, 0, sizeof(gt_gap_ms));
    static uint64_t pairs[2 * GT_INTERVALS];
    uint32_t n = 0;
    for (uint32_t i = 0; i < gt.iv_count; ++i)
        if (kind_mask & (1u << gt.iv[i].kind)) { pairs[2 * n] = gt.iv[i].start; pairs[2 * n + 1] = gt.iv[i].end; ++n; }
    if (!n) return 0;
    qsort(pairs, n, 2 * sizeof(uint64_t), gt_cmp);
    double total = 0;
    uint64_t cs = pairs[0], ce = pairs[1];
    if (first) *first = pairs[0];
    uint64_t maxend = ce;
    for (uint32_t i = 1; i < n; ++i) {
        const uint64_t s0 = pairs[2 * i], e0 = pairs[2 * i + 1];
        if (e0 > maxend) maxend = e0;
        if (s0 <= ce) { if (e0 > ce) ce = e0; continue; }
        total += (double)(ce - cs);
        gt_gap((double)(s0 - ce) * gt.period_ns);
        cs = s0; ce = e0;
    }
    total += (double)(ce - cs);
    if (last) *last = maxend;
    return total * gt.period_ns;
}

static void gputime_frame(void)
{
    gp_frame();
    if (!gt.on) return;
    pthread_mutex_lock(&gt.lock);
    ++gt.frames;
    const uint64_t now = now_ns();
    if (gt_tl_active(now) && gt_tl.calibrate && gt.d) {
        const VkCalibratedTimestampInfoKHR domain = {.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,
                                                     .timeDomain = VK_TIME_DOMAIN_DEVICE_KHR};
        uint64_t device = 0, deviation = 0;
        const uint64_t before = now_ns();
        const VkResult calibrated = gt_tl.calibrate(gt.d->device, 1, &domain, &device, &deviation);
        const uint64_t after = now_ns();
        if (calibrated == VK_SUCCESS)
            fprintf(stderr, "READY_GT_CAL host0=%llu host1=%llu device=%llu\n", (unsigned long long)(before / 1000),
                    (unsigned long long)(after / 1000), (unsigned long long)device);
    }
    /* Drain with each completed frame instead of blocking the next submit
     * behind a full ring of results. Adaptive pacing already drains here. */
    if (!reflex_adaptive()) gt_collect();
    if (now - gt.window_start_ns >= UINT64_C(5000000000)) {
        uint64_t first = 0, last = 0;
        const double game = gt_union(1, NULL, NULL), enc = gt_union(2, NULL, NULL), comp = gt_union(4, NULL, NULL);
        const double all = gt_union(7, &first, &last);
        const double span = (double)(last - first) * gt.period_ns;
        const double f = gt.frames ? (double)gt.frames : 1;
        /* PyroWave bitstream the GPU wrote for the Mac over this window. */
        static uint64_t last_pw_bytes, last_pw_frames;
        const uint64_t pw_bytes = atomic_load(&stat_pyrowave_bytes), pw_frames = atomic_load(&stat_pyrowave_frames);
        const double pw_kib = pw_frames > last_pw_frames ?
            (double)(pw_bytes - last_pw_bytes) / (double)(pw_frames - last_pw_frames) / 1024.0 : 0;
        last_pw_bytes = pw_bytes;
        last_pw_frames = pw_frames;
        if (gputime_logging())
        fprintf(stderr, "READY_GPUTIME frames=%llu fps=%.1f busy_pct=%.1f union_ms=%.3f game_ms=%.3f encode_ms=%.3f "
                "idle_ms=%.3f intervals=%u pyrowave_kib_per_frame=%.1f compute_ms=%.3f\n", (unsigned long long)gt.frames,
                gt.frames / ((now - gt.window_start_ns) / 1e9),
                span > 0 ? 100.0 * all / span : 0, all / f / 1e6, game / f / 1e6, enc / f / 1e6,
                span > all ? (span - all) / f / 1e6 : 0, gt.iv_count, pw_kib, comp / f / 1e6);
        if (gputime_logging()) {
            char line[512];
            int used = snprintf(line, sizeof(line), "READY_GPUTIME gaps_per_frame(count/ms):");
            static const char *const names[8] = {"<0.1", "<0.5", "<1", "<2", "<5", "<10", "<20", ">=20"};
            for (unsigned b = 0; b < 8 && used < (int)sizeof(line); ++b)
                used += snprintf(line + used, sizeof(line) - used, " %s=%.1f/%.2f", names[b], gt_gap_count[b] / f,
                                 gt_gap_ms[b] / f);
            fprintf(stderr, "%s\n", line);
        }
        gt.iv_count = 0;
        gt.frames = 0;
        gt.window_start_ns = now;
    }
    pthread_mutex_unlock(&gt.lock);
}

static void gputime_encode_begin(VkCommandBuffer cmd, uint32_t image)
{
    if (!gt.on || image >= MAX_IMAGES) return;
    const uint32_t q = 2 * GT_SLOTS + 2 * image;
    gt.CmdResetQueryPool(cmd, gt.pool, q, 2);
    gt.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, gt.pool, q);
}
static void gputime_encode_end(VkCommandBuffer cmd, uint32_t image)
{
    if (!gt.on || image >= MAX_IMAGES) return;
    gt.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gt.pool, 2 * GT_SLOTS + 2 * image + 1);
}
static void gputime_encode_done(uint32_t image)
{
    if (!gt.on || image >= MAX_IMAGES) return;
    uint64_t v[4] = {0};
    pthread_mutex_lock(&gt.lock);
    if (gt.GetQueryPoolResults(gt.d->device, gt.pool, 2 * GT_SLOTS + 2 * image, 2, sizeof(v), v, 2 * sizeof(uint64_t),
                               VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) == VK_SUCCESS && v[1] && v[3])
        gt_add(v[0], v[2], 1);
    pthread_mutex_unlock(&gt.lock);
}

static _Thread_local VkQueue gt_xqueue; /* set by gt_queue_owner when the queue is in the compute bank */
/* The device that owns queue (NULL if never seen) and whether it is timed. */
static device_record *gt_queue_owner(VkQueue queue, bool *timed)
{
    device_record *owner = NULL;
    *timed = false;
    pthread_mutex_lock(&gt.lock);
    for (uint32_t i = 0; i < gt.queue_count; ++i)
        if (gt.queues[i].queue == queue) {
            owner = gt.queues[i].d;
            *timed = gt.on && owner == gt.d && (gt.queues[i].family == gt.family || gt.queues[i].family == gt.xfamily);
            if (*timed && gt.queues[i].family == gt.xfamily) gt_xqueue = queue;
            break;
        }
    pthread_mutex_unlock(&gt.lock);
    return owner;
}

/* Device teardown: drop its queues; if it was the timed one, release the
 * timer so the next device can take it. */
static void gputime_device_gone(device_record *d)
{
    pthread_mutex_lock(&gt.lock);
    for (uint32_t i = 0; i < gt.queue_count;) {
        if (gt.queues[i].d == d) gt.queues[i] = gt.queues[--gt.queue_count];
        else ++i;
    }
    const bool mine = gt.d == d;
    VkQueryPool pool = gt.pool;
    gt_events *events = gt.events;
    VkCommandPool cmdpool = gt.cmdpool, xcmdpool = gt.xcmdpool;
    if (mine) {
        gt.events = NULL;
        memset(gt_tl.submit0, 0, sizeof(gt_tl.submit0));
        gt.on = false; gt.d = NULL; gt.pool = VK_NULL_HANDLE; gt.cmdpool = VK_NULL_HANDLE;
        memset(gt.state, 0, sizeof(gt.state)); gt.next = 0; gt.iv_count = 0; gt.frames = 0;
        memset(gt.xstate, 0, sizeof(gt.xstate)); gt.xnext = 0; gt.xcmdpool = VK_NULL_HANDLE; gt.xfamily = UINT32_MAX;
    }
    pthread_mutex_unlock(&gt.lock);
    if (mine) {
        if (d->DeviceWaitIdle) (void)d->DeviceWaitIdle(d->device);
        PFN_vkDestroyQueryPool destroy_pool = (PFN_vkDestroyQueryPool)d->GetDeviceProcAddr(d->device, "vkDestroyQueryPool");
        if (pool && destroy_pool) destroy_pool(d->device, pool, NULL);
        if (cmdpool) d->DestroyCommandPool(d->device, cmdpool, NULL);
        if (xcmdpool) d->DestroyCommandPool(d->device, xcmdpool, NULL);
        gt_destroy_events(d, events);
    }
}

/* A free slot (harvesting first), or UINT32_MAX: that submission goes untimed. */
static uint32_t gt_slot(bool compute)
{
    pthread_mutex_lock(&gt.lock);
    uint8_t *state = compute ? gt.xstate : gt.state;
    uint32_t *nextp = compute ? &gt.xnext : &gt.next;
    uint32_t k = *nextp % GT_SLOTS;
    if (state[k]) gt_collect();
    uint32_t slot = UINT32_MAX;
    if (state[k] == GT_FREE) { state[k] = GT_SUBMITTING; slot = k; ++*nextp; }
    pthread_mutex_unlock(&gt.lock);
    return slot;
}

/* Publish both host timestamps before the collector can inspect the slot. */
static void gt_submitted(bool compute, uint32_t slot, VkResult result)
{
    pthread_mutex_lock(&gt.lock);
    if (result != VK_SUCCESS) gt_tl.submit0[compute][slot] = 0;
    (compute ? gt.xstate : gt.state)[slot] = result == VK_SUCCESS ? GT_SUBMITTED : GT_FREE;
    pthread_mutex_unlock(&gt.lock);
}

static VKAPI_ATTR void VKAPI_CALL gt_get_device_queue(VkDevice device, uint32_t family, uint32_t index, VkQueue *queue)
{
    device_record *d = find_device(device);
    PFN_vkGetDeviceQueue get = d ? d->GetDeviceQueue : (PFN_vkGetDeviceQueue)next.next_device(device, "vkGetDeviceQueue");
    get(device, family, index, queue);
    pthread_mutex_lock(&gt.lock);
    bool known = false;
    for (uint32_t i = 0; i < gt.queue_count; ++i) if (gt.queues[i].queue == *queue) known = true;
    if (!known && gt.queue_count < 64) {
        gt.queues[gt.queue_count].queue = *queue; gt.queues[gt.queue_count].d = d; gt.queues[gt.queue_count++].family = family;
    }
    pthread_mutex_unlock(&gt.lock);
}

static VKAPI_ATTR void VKAPI_CALL gt_get_device_queue2(VkDevice device, const VkDeviceQueueInfo2 *info, VkQueue *queue)
{
    device_record *d = find_device(device);
    PFN_vkGetDeviceQueue2 get = (PFN_vkGetDeviceQueue2)(d ? d->GetDeviceProcAddr(device, "vkGetDeviceQueue2") :
                                                          next.next_device(device, "vkGetDeviceQueue2"));
    get(device, info, queue);
    pthread_mutex_lock(&gt.lock);
    if (gt.queue_count < 64) {
        gt.queues[gt.queue_count].queue = *queue; gt.queues[gt.queue_count].d = d;
        gt.queues[gt.queue_count++].family = info->queueFamilyIndex;
    }
    pthread_mutex_unlock(&gt.lock);
}

/* The application's batches are passed unchanged (their pNext chains, e.g.
 * VkDeviceGroupSubmitInfo, size arrays by their own command buffer count):
 * the timestamps go in one batch before and one after them, same call. */
static VkResult gt_queue_submit_locked(device_record *d, VkQueue queue, uint32_t count, const VkSubmitInfo *infos,
                                       VkFence fence, bool timed);
static VkResult gt_queue_submit2_locked(PFN_vkQueueSubmit2 submit2, VkQueue queue, uint32_t count, const VkSubmitInfo2 *infos,
                                        VkFence fence, bool timed);
static pthread_mutex_t *shared_lock(device_record *d, VkQueue queue);
static VKAPI_ATTR VkResult VKAPI_CALL gt_queue_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *infos, VkFence fence)
{
    bool timed = false;
    device_record *d = gt_queue_owner(queue, &timed);
    if (!d) d = gt.d ? gt.d : devices;
    pthread_mutex_t *shared = shared_lock(d, queue);
    if (shared) pthread_mutex_lock(shared);
    const VkResult result = gt_queue_submit_locked(d, queue, count, infos, fence, timed);
    if (shared) pthread_mutex_unlock(shared);
    return result;
}
static VkResult gt_queue_submit_locked(device_record *d, VkQueue queue, uint32_t count, const VkSubmitInfo *infos,
                                       VkFence fence, bool timed)
{
    const bool compute = timed && gt_xqueue == queue;
    const uint32_t slot = timed && count ? gt_slot(compute) : UINT32_MAX;
    if (slot == UINT32_MAX) {
        VkSubmitInfo local[16];
        bool stripped = false;
        if (strip_submit_ids_wanted() && count <= 16) {
            for (uint32_t k = 0; k < count; ++k) { local[k] = infos[k]; local[k].pNext = strip_latency_id(infos[k].pNext, &stripped); }
            if (stripped) infos = local;
        }
        return d->QueueSubmit(queue, count, infos, fence);
    }
    VkSubmitInfo *all = malloc((count + 2) * sizeof(*all));
    all[0] = (VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                            .pCommandBuffers = compute ? &gt.xbegin[slot] : &gt.begin[slot]};
    memcpy(all + 1, infos, count * sizeof(*all));
    if (strip_submit_ids_wanted()) { bool stripped = false; for (uint32_t k = 1; k <= count; ++k) all[k].pNext = strip_latency_id(all[k].pNext, &stripped); }
    all[count + 1] = (VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                                    .pCommandBuffers = compute ? &gt.xend[slot] : &gt.end[slot]};
    const uint64_t tl_before = now_ns();
    const bool tl = gt_tl_active(tl_before) || reflex_adaptive();
    if (tl) {
        gt_tl.thread[compute][slot] = dtrace_tid();
        gt_tl.submit1[compute][slot] = 0;
        gt_tl.submit0[compute][slot] = tl_before;
        gt_tl.print[compute][slot] = gt_tl_active(tl_before);
    }
    const VkResult result = d->QueueSubmit(queue, count + 2, all, fence);
    if (tl) gt_tl.submit1[compute][slot] = now_ns();
    if (subtrace_on()) {
        uint64_t frame = 0; uint32_t cbs = 0;
        for (uint32_t k = 0; k < count; ++k) { if (!frame) frame = subtrace_frame(infos[k].pNext); cbs += infos[k].commandBufferCount; }
        char sig[256];
        subtrace_signals1(infos, count, sig, sizeof(sig));
        subtrace_gt(frame, compute, slot, cbs, tl_before, sig);
    }
    gt_submitted(compute, slot, result);
    free(all);
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL gt_queue_submit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *infos, VkFence fence)
{
    { static atomic_bool reported; x18_mode_check("vkQueueSubmit2", &reported); }
    bool timed = false;
    device_record *d = gt_queue_owner(queue, &timed);
    if (!d) d = gt.d ? gt.d : devices;
    PFN_vkQueueSubmit2 submit2 = (PFN_vkQueueSubmit2)d->GetDeviceProcAddr(d->device, "vkQueueSubmit2");
    if (!submit2) submit2 = (PFN_vkQueueSubmit2)d->GetDeviceProcAddr(d->device, "vkQueueSubmit2KHR");
    pthread_mutex_t *shared = shared_lock(d, queue);
    if (shared) pthread_mutex_lock(shared);
    const VkResult result = gt_queue_submit2_locked(submit2, queue, count, infos, fence, timed);
    if (shared) pthread_mutex_unlock(shared);
    return result;
}
static VkResult gt_queue_submit2_locked(PFN_vkQueueSubmit2 submit2, VkQueue queue, uint32_t count, const VkSubmitInfo2 *infos,
                                        VkFence fence, bool timed)
{
    const bool compute = timed && gt_xqueue == queue;
    const uint32_t slot = timed && count && submit2 ? gt_slot(compute) : UINT32_MAX;
    if (slot == UINT32_MAX) {
        VkSubmitInfo2 local[16];
        bool stripped = false;
        if (strip_submit_ids_wanted() && count <= 16) {
            for (uint32_t k = 0; k < count; ++k) { local[k] = infos[k]; local[k].pNext = strip_latency_id(infos[k].pNext, &stripped); }
            if (stripped) infos = local;
        }
        return submit2(queue, count, infos, fence);
    }
    const VkCommandBufferSubmitInfo b = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                         .commandBuffer = compute ? gt.xbegin[slot] : gt.begin[slot]};
    const VkCommandBufferSubmitInfo e = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                         .commandBuffer = compute ? gt.xend[slot] : gt.end[slot]};
    VkSubmitInfo2 *all = malloc((count + 2) * sizeof(*all));
    all[0] = (VkSubmitInfo2){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &b};
    memcpy(all + 1, infos, count * sizeof(*all));
    if (strip_submit_ids_wanted()) { bool stripped = false; for (uint32_t k = 1; k <= count; ++k) all[k].pNext = strip_latency_id(all[k].pNext, &stripped); }
    all[count + 1] = (VkSubmitInfo2){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &e};
    const uint64_t tl_before = now_ns();
    const bool tl = gt_tl_active(tl_before) || reflex_adaptive();
    if (tl) {
        gt_tl.thread[compute][slot] = dtrace_tid();
        gt_tl.submit1[compute][slot] = 0;
        gt_tl.submit0[compute][slot] = tl_before;
        gt_tl.print[compute][slot] = gt_tl_active(tl_before);
    }
    const VkResult result = submit2(queue, count + 2, all, fence);
    if (tl) gt_tl.submit1[compute][slot] = now_ns();
    if (subtrace_on()) {
        uint64_t frame = 0; uint32_t cbs = 0;
        for (uint32_t k = 0; k < count; ++k) { if (!frame) frame = subtrace_frame(infos[k].pNext); cbs += infos[k].commandBufferInfoCount; }
        char sig[256];
        subtrace_signals2(infos, count, sig, sizeof(sig));
        subtrace_gt(frame, compute, slot, cbs, tl_before, sig);
    }
    gt_submitted(compute, slot, result);
    free(all);
    return result;
}

static bool dtrace_enabled(void)
{
    static int on = -1;
    if (on < 0) on = getenv("READY_DISPLAY_TRACE") && getenv("READY_DISPLAY_TRACE")[0] == '1';
    return on;
}

static uint64_t dtrace_tid(void)
{
    uint64_t tid = 0;
    pthread_threadid_np(NULL, &tid);
    return tid;
}

static PFN_vkVoidFunction dtrace_next(VkDevice device, const char *name)
{
    pthread_mutex_lock(&lock);
    device_record *r = device ? NULL : devices;
    if (device) for (r = devices; r && r->device != device; r = r->next) {}
    PFN_vkVoidFunction f = r ? r->GetDeviceProcAddr(r->device, name) : NULL;
    pthread_mutex_unlock(&lock);
    return f;
}

static VKAPI_ATTR VkResult VKAPI_CALL stream_device_wait_idle(VkDevice device)
{
    device_record *d = find_device(device);
    if (!d || !d->DeviceWaitIdle) return VK_ERROR_DEVICE_LOST;
    /* A mailbox worker may still submit the selected image on a private
     * compute or transfer queue. Never wait for the worker under its locks. */
    dispatch_group_wait(d->stream_jobs, DISPATCH_TIME_FOREVER);
    return d->DeviceWaitIdle(device);
}

static VKAPI_ATTR VkResult VKAPI_CALL dt_device_wait_idle(VkDevice device)
{
    fprintf(stderr, "READY_DTRACE tid=%llu DeviceWaitIdle begin frame=%llu\n", (unsigned long long)dtrace_tid(), (unsigned long long)atomic_load(&stat_presented));
    VkResult r = stream_device_wait_idle(device);
    fprintf(stderr, "READY_DTRACE tid=%llu DeviceWaitIdle end=%d\n", (unsigned long long)dtrace_tid(), r);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL dt_queue_wait_idle(VkQueue queue)
{
    PFN_vkQueueWaitIdle f = (PFN_vkQueueWaitIdle)dtrace_next(VK_NULL_HANDLE, "vkQueueWaitIdle");
    fprintf(stderr, "READY_DTRACE tid=%llu QueueWaitIdle %p begin frame=%llu\n", (unsigned long long)dtrace_tid(), (void *)queue, (unsigned long long)atomic_load(&stat_presented));
    VkResult r = f ? f(queue) : VK_ERROR_DEVICE_LOST;
    fprintf(stderr, "READY_DTRACE tid=%llu QueueWaitIdle end=%d\n", (unsigned long long)dtrace_tid(), r);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL dt_wait_for_fences(VkDevice device, uint32_t count, const VkFence *fences, VkBool32 all, uint64_t timeout)
{
    PFN_vkWaitForFences f = (PFN_vkWaitForFences)dtrace_next(device, "vkWaitForFences");
    if (timeout > UINT64_C(1000000000))
        fprintf(stderr, "READY_DTRACE tid=%llu WaitForFences begin count=%u fence0=%#llx frame=%llu\n", (unsigned long long)dtrace_tid(), count,
                count ? (unsigned long long)(uintptr_t)fences[0] : 0ULL, (unsigned long long)atomic_load(&stat_presented));
    const uint64_t t0 = now_ns();
    VkResult r = f ? f(device, count, fences, all, timeout) : VK_ERROR_DEVICE_LOST;
    const uint64_t ms = (now_ns() - t0) / 1000000;
    static _Atomic uint64_t calls;
    const uint64_t n = atomic_fetch_add(&calls, 1);
    if (ms >= 50 || r != VK_SUCCESS || n % 500 == 0)
        fprintf(stderr, "READY_DTRACE tid=%llu WaitForFences n=%llu count=%u fence0=%#llx timeout=%llu result=%d ms=%llu frame=%llu\n",
                (unsigned long long)dtrace_tid(), (unsigned long long)n, count, count ? (unsigned long long)(uintptr_t)fences[0] : 0ULL,
                (unsigned long long)timeout, r, (unsigned long long)ms, (unsigned long long)atomic_load(&stat_presented));
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL dt_wait_semaphores(VkDevice device, const VkSemaphoreWaitInfo *info, uint64_t timeout)
{
    PFN_vkWaitSemaphores f = (PFN_vkWaitSemaphores)dtrace_next(device, "vkWaitSemaphores");
    if (!f) f = (PFN_vkWaitSemaphores)dtrace_next(device, "vkWaitSemaphoresKHR");
    const uint64_t t0 = now_ns();
    VkResult r = f ? f(device, info, timeout) : VK_ERROR_DEVICE_LOST;
    const uint64_t ms = (now_ns() - t0) / 1000000;
    if (ms >= 50 || r != VK_SUCCESS)
        fprintf(stderr, "READY_DTRACE tid=%llu WaitSemaphores count=%u value0=%llu timeout=%llu result=%d ms=%llu frame=%llu\n",
                (unsigned long long)dtrace_tid(), info ? info->semaphoreCount : 0,
                info && info->semaphoreCount ? (unsigned long long)info->pValues[0] : 0ULL, (unsigned long long)timeout, r,
                (unsigned long long)ms, (unsigned long long)atomic_load(&stat_presented));
    return r;
}

/* HDR metadata for a bridged monitor swapchain goes to the driver's own. */
static VKAPI_ATTR void VKAPI_CALL set_hdr_metadata(VkDevice device, uint32_t count, const VkSwapchainKHR *swapchains,
                                                   const VkHdrMetadataEXT *metadata)
{
    PFN_vkSetHdrMetadataEXT next_fn = (PFN_vkSetHdrMetadataEXT)dtrace_next(device, "vkSetHdrMetadataEXT");
    if (!next_fn || !count) return;
    VkSwapchainKHR mapped[16];
    const uint32_t n = count < 16 ? count : 16;
    for (uint32_t k = 0; k < n; ++k) {
        ready_swapchain *s = swapchain_from(swapchains[k]);
        if (s && !s->display) return; /* the driver does not know it */
        mapped[k] = s ? s->native : swapchains[k];
    }
    static atomic_bool reported;
    if (!atomic_exchange(&reported, true) && metadata)
        fprintf(stderr, "READY_DISPLAY hdr_metadata max_cll=%.0f max_fall=%.0f max_luminance=%.0f min_luminance=%.4f\n",
                metadata->maxContentLightLevel, metadata->maxFrameAverageLightLevel, metadata->maxLuminance,
                metadata->minLuminance);
    next_fn(device, n, mapped, metadata);
}

static VKAPI_ATTR VkResult VKAPI_CALL wait_for_present(VkDevice device, VkSwapchainKHR swapchain, uint64_t present_id,
                                                        uint64_t timeout)
{
    ready_swapchain *s = swapchain_from(swapchain);
    /* Every layer swapchain, bridged ones included, completes ids itself. */
    if (s && ll_wait(s, present_id, timeout)) return VK_SUCCESS;
    if (s) return present_wait_ours(s, present_id, timeout);
    ready_swapchain *shadow = direct_reflex_swapchain(swapchain);
    if (shadow && ll_wait(shadow, present_id, timeout)) return VK_SUCCESS;
    PFN_vkWaitForPresentKHR next_fn = (PFN_vkWaitForPresentKHR)dtrace_next(device, "vkWaitForPresentKHR");
    if (!next_fn) return VK_ERROR_EXTENSION_NOT_PRESENT;
    return next_fn(device, s ? s->native : swapchain, present_id, timeout);
}

static VKAPI_ATTR VkResult VKAPI_CALL wait_for_present2(VkDevice device, VkSwapchainKHR swapchain,
                                                         const VkPresentWait2InfoKHR *info)
{
    ready_swapchain *s = swapchain_from(swapchain);
    if (s && info && ll_wait(s, info->presentId, info->timeout)) return VK_SUCCESS;
    if (s) return info ? present_wait_ours(s, info->presentId, info->timeout) : VK_ERROR_UNKNOWN;
    ready_swapchain *shadow = info ? direct_reflex_swapchain(swapchain) : NULL;
    if (shadow && ll_wait(shadow, info->presentId, info->timeout)) return VK_SUCCESS;
    PFN_vkWaitForPresent2KHR next_fn = (PFN_vkWaitForPresent2KHR)dtrace_next(device, "vkWaitForPresent2KHR");
    if (!next_fn) return VK_ERROR_EXTENSION_NOT_PRESENT;
    return next_fn(device, s ? s->native : swapchain, info);
}

/* ------------------------------------------------ Reflex: adaptive margin
 * The sleep keeps a queue in front of the GPU (the margin) because games submit a frame in
 * pieces: early in the frame they produce work more slowly than the GPU runs it. Too little queue
 * and the GPU waits for submissions (frames per second lost); too much and every frame waits in
 * the queue (latency). Per frame, from GPU timestamps of every submission (GPUTIME, silent):
 *   gpu_starved   GPU idle because the next graphics submission had not been made yet
 *   first_job_queue  how long the frame's first graphics submission waited for the GPU
 * Rule (deterministic): when the median of gpu_starved over the last 8 frames exceeds 0.3 ms the
 * margin grows by 0.5 ms and stays for `hold` frames (60, doubling while starvation keeps coming
 * back, at most 960); otherwise it shrinks by 0.25 ms every 30 frames, down to 0. Bounds 0-12 ms.
 * Cyberpunk 2077 (RTX 3090, 4K DLSS Quality) settles where its submissions catch up with the GPU.
 * READY_REFLEX_ADAPTIVE=1 turns it on (experimental, see reflex_adaptive); otherwise the margin
 * is fixed (READY_REFLEX_MARGIN_US). Lock l held. */
static int rj_start_compare(const void *a, const void *b)
{
    const uint64_t x = ((const uint64_t *)a)[1], y = ((const uint64_t *)b)[1];
    return x < y ? -1 : x > y;
}
static void reflex_frame_metrics(ready_swapchain *s, latency_state *l, lat_frame *f)
{
    if (!reflex_adaptive() || !gt.on || !f) return;
    enum { MAXJ = 512 };
    uint64_t raw[MAXJ][4];
    unsigned n = 0;
    pthread_mutex_lock(&gt.lock);
    gt_collect();
    uint64_t from = l->rj_seen;
    if (rj_count - from > RJ_SLOTS) from = rj_count - RJ_SLOTS;
    for (uint64_t i = from; i < rj_count && n < MAXJ; ++i) {
        const uint32_t k = (uint32_t)(i % RJ_SLOTS);
        raw[n][0] = rj[k].submit1; raw[n][1] = rj[k].gpu0; raw[n][2] = rj[k].gpu1; raw[n][3] = rj[k].compute;
        ++n;
    }
    l->rj_seen = rj_count;
    pthread_mutex_unlock(&gt.lock);
    /* New jobs join the pending ones (graphics and async compute alike: the GPU is idle only
     * when no queue of the game runs anything). */
    uint64_t newest_end = 0;
    for (unsigned i = 0; i < n && l->pending_n < 1024; ++i) {
        const uint64_t start = lat_device_to_host(s, l, raw[i][1]), end = lat_device_to_host(s, l, raw[i][2]);
        if (!start || end < start) continue;
        uint64_t *p = l->pending[l->pending_n++];
        p[0] = raw[i][0]; p[1] = start; p[2] = end; p[3] = raw[i][3];
    }
    if (!l->pending_n) return;
    qsort(l->pending, l->pending_n, sizeof(l->pending[0]), rj_start_compare);
    for (unsigned i = 0; i < l->pending_n; ++i) if (l->pending[i][2] > newest_end) newest_end = l->pending[i][2];
    /* Jobs finish out of order across queues: judge only jobs that started more than 40 ms before
     * the newest finished one (no job of a game frame runs that long), keep the rest. */
    const uint64_t horizon = newest_end > 40000000u ? newest_end - 40000000u : 0;
    double starved = 0;
    uint64_t first_submit = 0;
    const uint64_t frame_first = f->marker[LM_RS_START] ? f->marker[LM_RS_START] : f->present;
    unsigned judged = 0;
    for (; judged < l->pending_n && l->pending[judged][1] < horizon; ++judged) {
        const uint64_t *j = l->pending[judged];
        if (l->gfx_end && j[0] > l->gfx_end && j[1] > l->gfx_end) starved += (double)(j[1] - l->gfx_end);
        if (j[2] > l->gfx_end) l->gfx_end = j[2];
    }
    for (unsigned i = 0; i < l->pending_n; ++i) {
        const uint64_t *j = l->pending[i];
        if (!j[3] && frame_first && j[0] >= frame_first && (!first_submit || j[0] < first_submit)) {
            first_submit = j[0];
            f->gpu_start = j[1];
            f->first_queue_ns = (double)(j[1] - j[0]);
        }
    }
    memmove(l->pending, l->pending + judged, (l->pending_n - judged) * sizeof(l->pending[0]));
    l->pending_n -= judged;
    if (!judged) return;
    f->gpu_starved_ns = starved;
    /* The rule. */
    l->starve_hist[l->hist_i++ % 8] = (float)(starved / 1e6);
    if (l->hist_n < 8) { ++l->hist_n; return; }
    float sorted[8];
    memcpy(sorted, l->starve_hist, sizeof(sorted));
    for (int a = 1; a < 8; ++a) for (int b = a; b > 0 && sorted[b - 1] > sorted[b]; --b) { float t = sorted[b]; sorted[b] = sorted[b - 1]; sorted[b - 1] = t; }
    const double median = (sorted[3] + sorted[4]) / 2;
    const double before = l->margin_ns;
    if (median > 0.3) {
        l->margin_ns = fmin(l->margin_ns + 500000.0, 12e6);
        l->hold = l->hold_base;
        l->hold_base = l->hold_base * 2 > 960 ? 960 : l->hold_base * 2;
        l->since_step = 0;
        l->quiet_steps = 0;
        l->hist_n = 0; /* judge the new margin on fresh frames */
    } else if (l->hold) {
        --l->hold;
    } else if (++l->since_step >= 30) {
        l->since_step = 0;
        if (l->margin_ns >= 250000.0) {
            l->margin_ns -= 250000.0;
            if (++l->quiet_steps >= 2 && l->hold_base > 60) l->hold_base /= 2;
        }
    }
    if (l->margin_ns != before && l->margin_logs++ < 400)
        fprintf(stderr, "READY_REFLEX margin=%.2f ms (was %.2f; gpu_starved median %.2f ms over 8 frames, first job queue %.2f ms, hold %u)\n",
                l->margin_ns / 1e6, before / 1e6, median, f->first_queue_ns / 1e6, l->hold);
}

/* ------------------------------------------------------ VK_NV_low_latency2
 * These calls name a swapchain. Every swapchain of the layer, a bridged
 * monitor swapchain included, is presented by the layer itself: its frames
 * reach the driver's swapchain through the layer's own blit and present, so
 * the application's markers and present ids never match the driver's
 * presents, and the driver's swapchain is created without latency mode.
 * The extension's contract is kept here: the sleep signals its semaphore
 * when the next frame may start, honoring the minimum interval the
 * application set; markers and timings have nothing to report. Swapchains
 * that are the driver's own (zero-copy direct display) are forwarded. */
static VKAPI_ATTR VkResult VKAPI_CALL set_latency_sleep_mode(VkDevice device, VkSwapchainKHR swapchain,
                                                              const VkLatencySleepModeInfoNV *info)
{
    ready_swapchain *s = swapchain_from(swapchain);
    if (!s) s = direct_reflex_swapchain(swapchain);
    if (s) {
        atomic_store(&s->latency_interval_ns, info && info->lowLatencyMode ? (uint64_t)info->minimumIntervalUs * 1000 : 0);
        const bool on = info && info->lowLatencyMode;
        /* Boost: the GPU at its top clock (Ready's backend; NVIDIA locked clocks, AMD perf level high). */
        {
            static atomic_int boost_said = -1;
            const int boost = on && info->lowLatencyBoost;
            typedef void (*boost_fn)(int);
            static boost_fn set_boost;
            static atomic_bool looked;
            if (!atomic_exchange(&looked, true)) set_boost = (boost_fn)dlsym(RTLD_DEFAULT, "ready_linux_gpu_low_latency_boost_v1");
            if (set_boost) set_boost(boost);
            if (atomic_exchange(&boost_said, boost) != boost)
                fprintf(stderr, "READY_PRESENT low latency boost=%d backend=%d\n", boost, set_boost != NULL);
        }
        if (atomic_exchange(&s->latency_mode, on) != on)
            fprintf(stderr, "READY_PRESENT low latency mode=%d boost=%d min_interval_us=%u reflex=%d\n", on,
                    info ? info->lowLatencyBoost : 0, info ? info->minimumIntervalUs : 0, reflex_enabled());
        if (on || latency_report_s() > 0) (void)lat_get(s);
        return VK_SUCCESS;
    }
    PFN_vkSetLatencySleepModeNV next_fn = (PFN_vkSetLatencySleepModeNV)dtrace_next(device, "vkSetLatencySleepModeNV");
    if (!next_fn) return VK_ERROR_EXTENSION_NOT_PRESENT;
    return next_fn(device, s ? s->native : swapchain, info);
}

static dispatch_group_t latency_jobs(device_record *d)
{
    void *jobs = atomic_load(&d->latency_jobs);
    if (!jobs) {
        dispatch_group_t group = dispatch_group_create();
        if (!group) return nil;
        void *owned = (void *)CFBridgingRetain(group);
        if (atomic_compare_exchange_strong(&d->latency_jobs, &jobs, owned)) jobs = owned;
        else CFBridgingRelease(owned);
    }
    return (__bridge dispatch_group_t)jobs;
}

static VKAPI_ATTR VkResult VKAPI_CALL latency_sleep(VkDevice device, VkSwapchainKHR swapchain, const VkLatencySleepInfoNV *info)
{
    ready_swapchain *s = swapchain_from(swapchain);
    if (!s) s = direct_reflex_swapchain(swapchain);
    if (s) {
        if (!info) return VK_ERROR_UNKNOWN;
        PFN_vkSignalSemaphore signal_fn = (PFN_vkSignalSemaphore)dtrace_next(device, "vkSignalSemaphore");
        if (!signal_fn) signal_fn = (PFN_vkSignalSemaphore)dtrace_next(device, "vkSignalSemaphoreKHR");
        if (!signal_fn) return VK_ERROR_EXTENSION_NOT_PRESENT;
        const VkSemaphoreSignalInfo signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                                              .semaphore = info->signalSemaphore, .value = info->value};
        latency_state *l = lat_get(s);
        if (!l) return VK_ERROR_OUT_OF_HOST_MEMORY;
        const int error = atomic_load(&l->signal_error);
        if (error) return error;
        dispatch_group_t jobs = latency_jobs(s->device);
        if (!jobs) return VK_ERROR_OUT_OF_HOST_MEMORY;
        const bool game = atomic_load(&s->latency_mode);
        const int forced = game ? 0 : low_latency_setting();
        const bool enabled = reflex_enabled() && (game || forced);
        const bool automatic = game && !reflex_adaptive() && !getenv("READY_REFLEX_MARGIN_US");
        const uint64_t interval = atomic_load(&s->latency_interval_ns);

        pthread_mutex_lock(&l->lock);
        l->app_sleep_at = now_ns();
        l->pace_kind = 0;
        if (!s->latency_worker) {
            dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
            dispatch_queue_t worker = dispatch_queue_create("app.ready.reflex", attr);
            if (worker) s->latency_worker = (void *)CFBridgingRetain(worker);
        }
        dispatch_queue_t queue = (__bridge dispatch_queue_t)s->latency_worker;
        pthread_mutex_unlock(&l->lock);
        if (!queue) return VK_ERROR_OUT_OF_HOST_MEMORY;
        if (forced && enabled) ll_say(l, 3);

        /* VK_NV_low_latency2 returns immediately. The caller can hold its
         * swapchain lock here, then wait on the timeline outside that lock.
         * Capture the signal by value. No caller-owned pointers are retained. */
        dispatch_group_async(jobs, queue, ^{
            lat_sleep_state(l, enabled, forced == 1 ? -2 : -1, automatic);
            const uint64_t earliest = l->last_wake_ns + interval;
            uint64_t now = now_ns();
            while (interval && now < earliest) {
                const uint64_t wait = earliest - now;
                const struct timespec pause = {(time_t)(wait / 1000000000u), (long)(wait % 1000000000u)};
                if (nanosleep(&pause, NULL) && errno != EINTR) break;
                now = now_ns();
            }
            l->last_wake_ns = now;
            const VkResult result = signal_fn(device, &signal);
            if (result != VK_SUCCESS) {
                atomic_store(&l->signal_error, (int)result);
                fprintf(stderr, "READY_PRESENT latency signal failed result=%d\n", result);
            }
        });
        return VK_SUCCESS;
    }
    PFN_vkLatencySleepNV next_fn = (PFN_vkLatencySleepNV)dtrace_next(device, "vkLatencySleepNV");
    if (!next_fn) return VK_ERROR_EXTENSION_NOT_PRESENT;
    if (info && subtrace_on()) {
        /* Wait here for the driver's wake-up (the application waits on it right after anyway). */
        const uint64_t t0 = now_ns();
        const VkResult r = next_fn(device, s ? s->native : swapchain, info);
        const uint64_t t1 = now_ns();
        PFN_vkWaitSemaphores wait_fn = (PFN_vkWaitSemaphores)dtrace_next(device, "vkWaitSemaphores");
        if (!wait_fn) wait_fn = (PFN_vkWaitSemaphores)dtrace_next(device, "vkWaitSemaphoresKHR");
        VkResult w = VK_NOT_READY;
        if (wait_fn && r == VK_SUCCESS) {
            const VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                            .pSemaphores = &info->signalSemaphore, .pValues = &info->value};
            w = wait_fn(device, &wi, UINT64_C(200000000));
        }
        fprintf(stderr, "READY_SLEEPT t=%llu call=%llu wake=%llu r=%d w=%d tid=%llu\n", (unsigned long long)(t0 / 1000),
                (unsigned long long)((t1 - t0) / 1000), (unsigned long long)((now_ns() - t0) / 1000), r, w,
                (unsigned long long)dtrace_tid());
        return r;
    }
    return next_fn(device, s ? s->native : swapchain, info);
}

static VKAPI_ATTR void VKAPI_CALL set_latency_marker(VkDevice device, VkSwapchainKHR swapchain,
                                                      const VkSetLatencyMarkerInfoNV *info)
{
    ready_swapchain *s = swapchain_from(swapchain);
    if (!s) s = direct_reflex_swapchain(swapchain);
    if (s) {
        if (info) lat_marker(s, info->presentID, (uint32_t)info->marker);
        return;
    }
    PFN_vkSetLatencyMarkerNV next_fn = (PFN_vkSetLatencyMarkerNV)dtrace_next(device, "vkSetLatencyMarkerNV");
    driver_frame_marker(swapchain, info);
    if (info && subtrace_on())
        fprintf(stderr, "READY_MARKT id=%llu marker=%u t=%llu tid=%llu\n", (unsigned long long)info->presentID, (unsigned)info->marker,
                (unsigned long long)(now_ns() / 1000), (unsigned long long)dtrace_tid());
    if (next_fn) next_fn(device, s ? s->native : swapchain, info);
}

/* The frames already on screen, oldest first, as NVIDIA's driver reports them (microseconds of
 * the layer's clock, CLOCK_UPTIME_RAW): markers; driver = the layer's present; OS render queue =
 * present until the GPU starts the frame; GPU = first graphics submission start to the end of the
 * game's work. Up to 64 frames; with pTimings NULL, the count available. */
static void latency_timings_ours(ready_swapchain *s, VkGetLatencyMarkerInfoNV *info)
{
    if (!info) return;
    latency_state *l = atomic_load(&s->lat);
    if (!l) { info->timingCount = 0; return; }
    const lat_frame *done[64];
    uint32_t n = 0;
    pthread_mutex_lock(&l->lock);
    const uint64_t last = l->presented_id;
    for (uint64_t id = last >= LAT_RING ? last - LAT_RING + 1 : 1; id <= last && n < 64; ++id) {
        const lat_frame *f = lat_frame_if(l, id);
        if (f && f->presented && f->game_end) done[n++] = f;
    }
    if (!info->pTimings) { info->timingCount = n; pthread_mutex_unlock(&l->lock); return; }
    const uint32_t count = info->timingCount < n ? info->timingCount : n;
    for (uint32_t i = 0; i < count; ++i) {
        const lat_frame *f = done[n - count + i];
        VkLatencyTimingsFrameReportNV *r = &info->pTimings[i];
#define US(x) ((x) / 1000)
        r->presentID = f->id;
        r->inputSampleTimeUs = US(f->marker[LM_INPUT]);
        r->simStartTimeUs = US(f->marker[LM_SIM_START]);
        r->simEndTimeUs = US(f->marker[LM_SIM_END]);
        r->renderSubmitStartTimeUs = US(f->marker[LM_RS_START]);
        r->renderSubmitEndTimeUs = US(f->marker[LM_RS_END]);
        r->presentStartTimeUs = US(f->marker[LM_PRESENT_START]);
        r->presentEndTimeUs = US(f->marker[LM_PRESENT_END]);
        r->driverStartTimeUs = US(f->present);
        r->driverEndTimeUs = US(f->present);
        r->osRenderQueueStartTimeUs = US(f->present);
        r->osRenderQueueEndTimeUs = US(f->gpu_start ? f->gpu_start : f->present);
        r->gpuRenderStartTimeUs = US(f->gpu_start ? f->gpu_start : f->present);
        r->gpuRenderEndTimeUs = US(f->game_end);
#undef US
    }
    info->timingCount = count;
    pthread_mutex_unlock(&l->lock);
}

static VKAPI_ATTR void VKAPI_CALL get_latency_timings(VkDevice device, VkSwapchainKHR swapchain, VkGetLatencyMarkerInfoNV *info)
{
    ready_swapchain *s = swapchain_from(swapchain);
    if (!s) s = direct_reflex_swapchain(swapchain);
    if (s) { latency_timings_ours(s, info); return; }
    PFN_vkGetLatencyTimingsNV next_fn = (PFN_vkGetLatencyTimingsNV)dtrace_next(device, "vkGetLatencyTimingsNV");
    if (next_fn) next_fn(device, s ? s->native : swapchain, info);
    else if (info) info->timingCount = 0;
}

/* --------------------------------------------------------- AMD Anti-Lag
 * VK_AMD_anti_lag (RADV exposes it; D3D12 games reach it through vkd3d-proton's
 * IAmdExtAntiLagApi, which AMD's Anti-Lag 2 SDK finds through amdxc64.dll). The driver's own
 * implementation (Mesa's frame pacer) cuts frames at its vkQueuePresentKHR and times them with
 * its own submissions; a layer swapchain's presents never reach the driver, so it would only
 * apply maxFPS. Here instead, with the machinery of Reflex above: the input stage (or a call
 * without presentation info, as vkd3d-proton makes once per frame) is the frame's simulation
 * start, numbered in call order. The input deadline uses the GPU completion timeline
 * (lat_input_deadline). A present is matched to the oldest
 * input frame not presented yet (or, with presentation info, to the frame whose PRESENT stage
 * named it).
 *   READY_ANTI_LAG  unset or "game": the application's mode (ON paces; OFF and DRIVER_CONTROL do
 *                   not); "1": paces whenever the application calls (driver-level Anti-Lag for
 *                   games with Anti-Lag 2, whatever their own setting); "0": never paces (frames
 *                   are still traced for READY_LATENCY).
 *   READY_ANTI_LAG_MARGIN_US  queue kept for the GPU (default 5000, as Reflex).
 * When the application presents to the driver's own swapchain (direct display), calls go to the
 * driver unchanged: there it sees the frame boundaries. */
static int anti_lag_setting(void)
{
    static int setting = -2;
    if (setting == -2) {
        const char *env = getenv("READY_ANTI_LAG");
        setting = !env || !*env || !strcmp(env, "game") ? -1 : env[0] == '0' ? 0 : 1;
    }
    return setting;
}

static VKAPI_ATTR void VKAPI_CALL anti_lag_update(VkDevice device, const VkAntiLagDataAMD *data)
{
    device_record *d = find_device(device);
    if (!d || !d->AntiLagUpdateAMD) return;
    atomic_store(&d->al_seen, true);
    if (!data || atomic_load(&al_driver_presents)) { d->AntiLagUpdateAMD(device, data); return; }
    const int setting = anti_lag_setting();
    const bool game_on = data->mode == VK_ANTI_LAG_MODE_ON_AMD;
    const bool on = setting == 1 || (setting < 0 && (game_on || low_latency_setting()));
    /* The queue kept for the GPU: Anti-Lag's margin; when only the low latency setting turned the
     * pacing on, that mode's (on: one GPU frame, ultra: its margin). */
    const double margin = setting < 0 && !game_on && low_latency_setting()
                              ? (low_latency_setting() == 2 ? low_latency_margin_ns() : -1) : anti_lag_margin_ns();
    static _Atomic int said_mode = -1;
    const int code = (int)on * 100 + (int)data->mode * 10 + (data->maxFPS ? 1 : 0);
    if (atomic_exchange(&said_mode, code) != code)
        fprintf(stderr, "READY_ANTILAG pacing=%d app_mode=%d max_fps=%u setting=%d presentation_info=%d margin_us=%.0f\n", on,
                (int)data->mode, data->maxFPS, setting, data->pPresentationInfo != NULL, anti_lag_margin_ns() / 1000);
    latency_state *l = atomic_load(&d->al_lat);
    if (!l) return; /* no layer present yet: the next one picks the swapchain */
    const VkAntiLagPresentationInfoAMD *stage = data->pPresentationInfo;
    if (stage && stage->stage == VK_ANTI_LAG_STAGE_PRESENT_AMD) {
        uint64_t id = 0;
        pthread_mutex_lock(&l->lock);
        const uint64_t last = l->max_marker_id, low = last >= LAT_RING ? last - LAT_RING + 1 : 1;
        for (uint64_t c = last; c >= low && c; --c) {
            const lat_frame *f = lat_frame_if(l, c);
            if (f && f->al_index == stage->frameIndex && !f->marker[LM_PRESENT_START]) { id = c; break; }
        }
        pthread_mutex_unlock(&l->lock);
        if (id) lat_marker_state(l, id, LM_PRESENT_START);
        return;
    }
    /* Input stage: the next frame begins after the sleep. */
    if (on && setting < 0 && !game_on) ll_say(l, 4);
    lat_sleep_servo(l, on, margin);
    if (on && data->maxFPS) {
        const uint64_t interval = UINT64_C(1000000000) / data->maxFPS;
        pthread_mutex_lock(&l->lock);
        const uint64_t last = l->al_last_wake;
        pthread_mutex_unlock(&l->lock);
        uint64_t now = now_ns();
        if (last && now < last + interval) {
            const uint64_t wait = last + interval - now;
            const struct timespec pause = {(time_t)(wait / 1000000000u), (long)(wait % 1000000000u)};
            (void)nanosleep(&pause, NULL);
        }
    }
    pthread_mutex_lock(&l->lock);
    l->al_last_wake = now_ns();
    l->al_used = true;
    l->al_on = on;
    const uint64_t id = ++l->al_next_id;
    lat_frame *f = lat_frame_for(l, id);
    f->al_index = stage ? stage->frameIndex : 0;
    pthread_mutex_unlock(&l->lock);
    lat_marker_state(l, id, LM_SIM_START);
    lat_marker_state(l, id, LM_INPUT);
}

/* ------------------------------------------------- shared queue locking
 * A queue the layer shares with the application (see create_device). The
 * owning device is found from the dispatch table pointer every dispatchable
 * handle starts with: a device and its queues share it. */
static device_record *queue_device(VkQueue queue)
{
    void *dispatch = *(void **)queue;
    pthread_mutex_lock(&lock);
    device_record *r = devices;
    while (r && *(void **)r->device != dispatch) r = r->next;
    pthread_mutex_unlock(&lock);
    return r;
}
static pthread_mutex_t *shared_lock(device_record *d, VkQueue queue)
{
    if (d && d->queue_shared && d->queue == queue) return &d->queue_lock;
    if (d && d->compute_shared && d->compute_queue == queue) return &d->compute_lock;
    return NULL;
}
static VKAPI_ATTR VkResult VKAPI_CALL sq_queue_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *infos, VkFence fence)
{
    device_record *d = queue_device(queue);
    if (!d) return VK_ERROR_DEVICE_LOST;
    pthread_mutex_t *l = shared_lock(d, queue);
    if (l) pthread_mutex_lock(l);
    const VkResult result = d->QueueSubmit(queue, count, infos, fence);
    if (l) pthread_mutex_unlock(l);
    return result;
}
static VKAPI_ATTR VkResult VKAPI_CALL sq_queue_submit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *infos, VkFence fence)
{
    device_record *d = queue_device(queue);
    if (!d || !d->QueueSubmit2) return VK_ERROR_DEVICE_LOST;
    pthread_mutex_t *l = shared_lock(d, queue);
    if (l) pthread_mutex_lock(l);
    const VkResult result = d->QueueSubmit2(queue, count, infos, fence);
    if (l) pthread_mutex_unlock(l);
    return result;
}
/* READY_SUBMIT_TRACE: every submission with its frame (VkLatencySubmissionPresentIdNV), host µs. */
static uint64_t subtrace_frame(const void *next)
{
    for (const VkBaseInStructure *b = next; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV) return ((const VkLatencySubmissionPresentIdNV *)b)->presentID;
    return 0;
}
static void subtrace_log(VkQueue queue, uint64_t frame, uint32_t count, uint32_t waits, uint32_t signals, uint32_t cbs,
                         uint64_t t0, uint64_t t1, VkResult result)
{
    fprintf(stderr, "READY_SUBT id=%llu t=%llu dur=%llu q=%p tid=%llu n=%u waits=%u signals=%u cbs=%u r=%d\n",
            (unsigned long long)frame, (unsigned long long)(t0 / 1000), (unsigned long long)((t1 - t0) / 1000), (void *)queue,
            (unsigned long long)dtrace_tid(), count, waits, signals, cbs, result);
}
/* With READY_GPUTIME's timeline: the frame of a timed submission (joins READY_GT_JOB by slot and submit time). */
static void subtrace_gt(uint64_t frame, bool compute, uint32_t slot, uint32_t cbs, uint64_t t0, const char *signals)
{
    fprintf(stderr, "READY_SUBG id=%llu q=%s slot=%u cbs=%u t=%llu sig=%s\n", (unsigned long long)frame, compute ? "compute" : "gfx", slot,
            cbs, (unsigned long long)(t0 / 1000), signals);
}
/* Timeline signals of a submission as "handle:value,..." ("-" if none). */
static void subtrace_signals1(const VkSubmitInfo *infos, uint32_t count, char *out, size_t size)
{
    size_t used = 0;
    out[0] = 0;
    for (uint32_t k = 0; k < count; ++k) {
        const VkTimelineSemaphoreSubmitInfo *tl = NULL;
        for (const VkBaseInStructure *b = infos[k].pNext; b; b = b->pNext)
            if (b->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) tl = (const VkTimelineSemaphoreSubmitInfo *)b;
        for (uint32_t j = 0; j < infos[k].signalSemaphoreCount && used + 40 < size; ++j)
            used += snprintf(out + used, size - used, "%s%llx:%llu", used ? "," : "", (unsigned long long)infos[k].pSignalSemaphores[j],
                             tl && j < tl->signalSemaphoreValueCount ? (unsigned long long)tl->pSignalSemaphoreValues[j] : 0ULL);
    }
    if (!used) snprintf(out, size, "-");
}
static void subtrace_signals2(const VkSubmitInfo2 *infos, uint32_t count, char *out, size_t size)
{
    size_t used = 0;
    out[0] = 0;
    for (uint32_t k = 0; k < count; ++k)
        for (uint32_t j = 0; j < infos[k].signalSemaphoreInfoCount && used + 40 < size; ++j)
            used += snprintf(out + used, size - used, "%s%llx:%llu", used ? "," : "",
                             (unsigned long long)infos[k].pSignalSemaphoreInfos[j].semaphore,
                             (unsigned long long)infos[k].pSignalSemaphoreInfos[j].value);
    if (!used) snprintf(out, size, "-");
}
/* READY_SUBMIT_TRACE: every vkWaitSemaphores in the window, entry/return host µs and what it waited for. */
static VKAPI_ATTR VkResult VKAPI_CALL st_wait_semaphores(VkDevice device, const VkSemaphoreWaitInfo *info, uint64_t timeout)
{
    static PFN_vkWaitSemaphores f;
    if (!f) f = (PFN_vkWaitSemaphores)dtrace_next(device, "vkWaitSemaphores");
    if (!f) f = (PFN_vkWaitSemaphores)dtrace_next(device, "vkWaitSemaphoresKHR");
    if (!f) return VK_ERROR_DEVICE_LOST;
    if (!subtrace_on() || !info) return f(device, info, timeout);
    const uint64_t t0 = now_ns();
    const VkResult r = f(device, info, timeout);
    const uint64_t t1 = now_ns();
    char what[256];
    size_t used = 0;
    what[0] = 0;
    for (uint32_t k = 0; k < info->semaphoreCount && used + 40 < sizeof(what); ++k)
        used += snprintf(what + used, sizeof(what) - used, "%s%llx:%llu", used ? "," : "", (unsigned long long)info->pSemaphores[k],
                         (unsigned long long)info->pValues[k]);
    fprintf(stderr, "READY_WAITT tid=%llu t0=%llu t1=%llu any=%d timeout=%llu r=%d on=%s\n", (unsigned long long)dtrace_tid(),
            (unsigned long long)(t0 / 1000), (unsigned long long)(t1 / 1000), (info->flags & VK_SEMAPHORE_WAIT_ANY_BIT) != 0,
            (unsigned long long)timeout, r, what);
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL st_queue_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *infos, VkFence fence)
{
    if (!subtrace_on()) return sq_queue_submit(queue, count, infos, fence);
    uint64_t frame = 0; uint32_t waits = 0, signals = 0, cbs = 0;
    for (uint32_t k = 0; k < count; ++k) {
        if (!frame) frame = subtrace_frame(infos[k].pNext);
        waits += infos[k].waitSemaphoreCount; signals += infos[k].signalSemaphoreCount; cbs += infos[k].commandBufferCount;
    }
    const uint64_t t0 = now_ns();
    const VkResult result = sq_queue_submit(queue, count, infos, fence);
    subtrace_log(queue, frame, count, waits, signals, cbs, t0, now_ns(), result);
    return result;
}
static VKAPI_ATTR VkResult VKAPI_CALL st_queue_submit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *infos, VkFence fence)
{
    if (!subtrace_on()) return sq_queue_submit2(queue, count, infos, fence);
    uint64_t frame = 0; uint32_t waits = 0, signals = 0, cbs = 0;
    for (uint32_t k = 0; k < count; ++k) {
        if (!frame) frame = subtrace_frame(infos[k].pNext);
        waits += infos[k].waitSemaphoreInfoCount; signals += infos[k].signalSemaphoreInfoCount; cbs += infos[k].commandBufferInfoCount;
    }
    const uint64_t t0 = now_ns();
    const VkResult result = sq_queue_submit2(queue, count, infos, fence);
    subtrace_log(queue, frame, count, waits, signals, cbs, t0, now_ns(), result);
    return result;
}
/* NVIDIA's driver (620.85, disassembled) tracks Reflex frames in one of two ways. With
 * VkLatencySubmissionPresentIdNV on submissions it closes frame N only when it builds the first
 * command buffer that carries id N+1, so on the monitor's swapchain (VK_KHR_display: the present
 * leaves nothing on the game's channel) every frame report holds the next frame's GPU start and
 * its Reflex oversleeps (RTX 3090, 2026-12-10: GPU-bound test 8.6 fps instead of ~45). Without
 * submission ids it closes the frame at vkQueuePresentKHR, by the present's id: reports match the
 * GPU (start within 0.02 ms). With the driver's Reflex on the monitor the submission ids are
 * therefore removed (they are always the first struct of vkd3d-proton's chain) and the present
 * gets the frame's id (driver_frame_present). READY_DISPLAY_SUBMIT_IDS=keep leaves them. */
static bool strip_submit_ids_wanted(void)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("READY_DISPLAY_SUBMIT_IDS"); on = driver_reflex_mode() && !(v && !strcmp(v, "keep")); }
    return on;
}
static const void *strip_latency_id(const void *next, bool *stripped)
{
    const VkBaseInStructure *b = next;
    if (b && b->sType == VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV) { *stripped = true; return b->pNext; }
    return next;
}
static VKAPI_ATTR VkResult VKAPI_CALL ls_queue_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *infos, VkFence fence)
{
    VkSubmitInfo local[16];
    bool stripped = false;
    if (count <= 16) {
        for (uint32_t k = 0; k < count; ++k) { local[k] = infos[k]; local[k].pNext = strip_latency_id(infos[k].pNext, &stripped); }
        if (stripped) infos = local;
    }
    return sq_queue_submit(queue, count, infos, fence);
}
static VKAPI_ATTR VkResult VKAPI_CALL ls_queue_submit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *infos, VkFence fence)
{
    VkSubmitInfo2 local[16];
    bool stripped = false;
    if (count <= 16) {
        for (uint32_t k = 0; k < count; ++k) { local[k] = infos[k]; local[k].pNext = strip_latency_id(infos[k].pNext, &stripped); }
        if (stripped) infos = local;
    }
    return sq_queue_submit2(queue, count, infos, fence);
}
static VKAPI_ATTR VkResult VKAPI_CALL sq_queue_bind_sparse(VkQueue queue, uint32_t count, const VkBindSparseInfo *infos, VkFence fence)
{
    device_record *d = queue_device(queue);
    if (!d || !d->QueueBindSparse) return VK_ERROR_DEVICE_LOST;
    pthread_mutex_t *l = shared_lock(d, queue);
    if (l) pthread_mutex_lock(l);
    const VkResult result = d->QueueBindSparse(queue, count, infos, fence);
    if (l) pthread_mutex_unlock(l);
    return result;
}
static VKAPI_ATTR VkResult VKAPI_CALL sq_queue_wait_idle(VkQueue queue)
{
    device_record *d = queue_device(queue);
    if (!d || !d->QueueWaitIdle) return VK_ERROR_DEVICE_LOST;
    pthread_mutex_t *l = shared_lock(d, queue);
    if (l) pthread_mutex_lock(l);
    const VkResult result = d->QueueWaitIdle(queue);
    if (l) pthread_mutex_unlock(l);
    return result;
}

/* ---------------------------------------------------------- SPIR-V dump
 * READY_SPIRV_DUMP=<directory>: write every shader module's SPIR-V as
 * <hash>.spv and log each pipeline creation (begin/end, thread, stage
 * hashes). A pipeline whose compilation kills the process is the last
 * "begin" without "end" on the crashing thread. Diagnostic only. */
static const char *spirv_dump_dir(void)
{
    static const char *dir;
    static int checked;
    if (!checked) { dir = getenv("READY_SPIRV_DUMP"); checked = 1; if (dir && !*dir) dir = NULL; }
    return dir;
}

static uint64_t spirv_hash(const uint32_t *code, size_t bytes)
{
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    const uint8_t *data = (const uint8_t *)code;
    for (size_t i = 0; i < bytes; ++i) { hash ^= data[i]; hash *= UINT64_C(0x100000001b3); }
    return hash;
}

static uint64_t spirv_store(const uint32_t *code, size_t bytes)
{
    const uint64_t hash = spirv_hash(code, bytes);
    char path[1024];
    snprintf(path, sizeof(path), "%s/%016llx.spv", spirv_dump_dir(), (unsigned long long)hash);
    if (access(path, F_OK) != 0) {
        char temporary[1100];
        snprintf(temporary, sizeof(temporary), "%s.%llu.tmp", path, (unsigned long long)dtrace_tid());
        FILE *file = fopen(temporary, "wb");
        if (file) {
            fwrite(code, 1, bytes, file);
            fclose(file);
            rename(temporary, path);
        }
    }
    return hash;
}

static pthread_mutex_t spirv_lock = PTHREAD_MUTEX_INITIALIZER;
static struct spirv_module { VkShaderModule module; uint64_t hash; } *spirv_modules;
static size_t spirv_module_count, spirv_module_capacity;

static uint64_t spirv_module_hash(VkShaderModule module)
{
    uint64_t hash = 0;
    pthread_mutex_lock(&spirv_lock);
    for (size_t i = spirv_module_count; i-- > 0;)
        if (spirv_modules[i].module == module) { hash = spirv_modules[i].hash; break; }
    pthread_mutex_unlock(&spirv_lock);
    return hash;
}

/* Linux driver code uses x18 as an ordinary register; the kernel only keeps
 * it across interrupts on threads whose custom x18 mode is on. Report (once
 * per call site) a thread that enters the driver with the mode off: its
 * driver state can be corrupted at any preemption. */
static void x18_mode_check(const char *where, atomic_bool *reported)
{
    static bool (*enabled)(void);
    static atomic_bool looked;
    if (!atomic_exchange(&looked, true)) enabled = (bool (*)(void))dlsym(RTLD_DEFAULT, "os_custom_x18_abi_enabled");
    if (enabled && !enabled() && !atomic_exchange(reported, true))
        fprintf(stderr, "READY_PRESENT x18 NOT preserved on thread %llu entering the driver (%s)\n",
                (unsigned long long)dtrace_tid(), where);
}

/* The module a driver should get instead of @info, or NULL when @info is fine
 * as it is. The caller frees the returned code after the call down. */
static atomic_uint_fast64_t spirv_fixup_modules, spirv_fixup_rewrites;
static uint32_t *spirv_fixed_info(VkDevice device, const VkShaderModuleCreateInfo *info, VkShaderModuleCreateInfo *fixed_info)
{
    if (!info || !info->pCode || (info->codeSize & 3)) return NULL;
    device_record *record = find_device(device);
    if (!record || !record->spirv_fixup) return NULL;
    size_t words = 0;
    unsigned rewrites = 0;
    uint32_t *fixed = ready_spirv_sink_bitcasts(info->pCode, info->codeSize / 4, &words, &rewrites);
    if (!fixed) return NULL;
    *fixed_info = *info;
    fixed_info->pCode = fixed;
    fixed_info->codeSize = words * 4;
    if (atomic_fetch_add(&spirv_fixup_modules, 1) == 0)
        fprintf(stderr, "READY_PRESENT spirv_fixup first module rewritten (%u vector bitcast extracts)\n", rewrites);
    atomic_fetch_add(&spirv_fixup_rewrites, rewrites);
    return fixed;
}

/* Pipelines may carry their SPIR-V inline (a VkShaderModuleCreateInfo in a
 * stage's pNext chain, module == VK_NULL_HANDLE). For those stages a module
 * is created from the normalized code and used for this one call. Returns
 * the stage array to pass down (@stages itself when nothing changes); the
 * temporary modules go in @temporary (same length as the stage array). */
static const VkPipelineShaderStageCreateInfo *spirv_fixed_stages(VkDevice device, const VkPipelineShaderStageCreateInfo *stages,
                                                                 uint32_t count, VkShaderModule *temporary)
{
    device_record *record = find_device(device);
    if (!record || !record->spirv_fixup || !stages) return stages;
    PFN_vkCreateShaderModule create = (PFN_vkCreateShaderModule)record->GetDeviceProcAddr(device, "vkCreateShaderModule");
    VkPipelineShaderStageCreateInfo *copy = NULL;
    for (uint32_t i = 0; i < count; ++i) {
        temporary[i] = VK_NULL_HANDLE;
        if (stages[i].module != VK_NULL_HANDLE || !create) continue;
        for (const VkBaseInStructure *chain = stages[i].pNext; chain; chain = chain->pNext) {
            if (chain->sType != VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) continue;
            VkShaderModuleCreateInfo fixed_info;
            uint32_t *fixed = spirv_fixed_info(device, (const VkShaderModuleCreateInfo *)chain, &fixed_info);
            if (!fixed) break;
            fixed_info.pNext = NULL;
            if (create(device, &fixed_info, NULL, &temporary[i]) == VK_SUCCESS) {
                if (!copy && (copy = malloc(count * sizeof(*copy)))) memcpy(copy, stages, count * sizeof(*copy));
                if (copy) copy[i].module = temporary[i];
            }
            free(fixed);
            break;
        }
    }
    return copy ? copy : stages;
}

static void spirv_release_stages(VkDevice device, const VkPipelineShaderStageCreateInfo *stages,
                                 const VkPipelineShaderStageCreateInfo *passed, uint32_t count, VkShaderModule *temporary)
{
    device_record *record = find_device(device);
    PFN_vkDestroyShaderModule destroy =
        record ? (PFN_vkDestroyShaderModule)record->GetDeviceProcAddr(device, "vkDestroyShaderModule") : NULL;
    for (uint32_t i = 0; i < count; ++i)
        if (temporary[i] != VK_NULL_HANDLE && destroy) destroy(device, temporary[i], NULL);
    if (passed != stages) free((void *)passed);
}

static VKAPI_ATTR VkResult VKAPI_CALL spirv_create_shader_module(VkDevice device, const VkShaderModuleCreateInfo *info,
                                                                const VkAllocationCallbacks *allocator, VkShaderModule *module)
{
    PFN_vkCreateShaderModule next_fn = (PFN_vkCreateShaderModule)dtrace_next(device, "vkCreateShaderModule");
    { static atomic_bool reported; x18_mode_check("vkCreateShaderModule", &reported); }
    const uint64_t hash = spirv_dump_dir() && info && info->pCode ? spirv_store(info->pCode, info->codeSize) : 0;
    VkShaderModuleCreateInfo fixed_info;
    uint32_t *fixed = spirv_fixed_info(device, info, &fixed_info);
    VkResult result = next_fn ? next_fn(device, fixed ? &fixed_info : info, allocator, module) : VK_ERROR_INITIALIZATION_FAILED;
    free(fixed);
    if (!spirv_dump_dir()) return result;
    if (result == VK_SUCCESS && module) {
        pthread_mutex_lock(&spirv_lock);
        if (spirv_module_count == spirv_module_capacity) {
            size_t capacity = spirv_module_capacity ? spirv_module_capacity * 2 : 1024;
            void *grown = realloc(spirv_modules, capacity * sizeof(*spirv_modules));
            if (grown) { spirv_modules = grown; spirv_module_capacity = capacity; }
        }
        if (spirv_module_count < spirv_module_capacity)
            spirv_modules[spirv_module_count++] = (struct spirv_module){*module, hash};
        pthread_mutex_unlock(&spirv_lock);
    }
    return result;
}

static void spirv_log_stages(const char *kind, uint32_t index, const VkPipelineShaderStageCreateInfo *stages, uint32_t count,
                             const void *pipeline_next)
{
    char line[2048];
    int at = snprintf(line, sizeof(line), "READY_SPIRV tid=%llu %s begin pipeline=%u", (unsigned long long)dtrace_tid(), kind, index);
    for (uint32_t i = 0; i < count && at < (int)sizeof(line) - 64; ++i) {
        uint64_t hash = stages[i].module ? spirv_module_hash(stages[i].module) : 0;
        if (!stages[i].module)
            for (const VkBaseInStructure *chain = stages[i].pNext; chain; chain = chain->pNext)
                if (chain->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
                    const VkShaderModuleCreateInfo *inline_info = (const VkShaderModuleCreateInfo *)chain;
                    hash = spirv_store(inline_info->pCode, inline_info->codeSize);
                }
        at += snprintf(line + at, sizeof(line) - (size_t)at, " stage%u=0x%x:%016llx", i, stages[i].stage, (unsigned long long)hash);
    }
    (void)pipeline_next;
    fprintf(stderr, "%s\n", line);
}

/* READY_SERIALIZE_PIPELINES=1: one pipeline compilation at a time
 * (diagnostic: separates compiler thread-safety problems from others). */
static bool serialize_pipelines(void)
{
    static int on = -1;
    if (on < 0) on = getenv("READY_SERIALIZE_PIPELINES") && getenv("READY_SERIALIZE_PIPELINES")[0] == '1';
    return on;
}
static pthread_mutex_t pipeline_compile_lock = PTHREAD_MUTEX_INITIALIZER;

static VKAPI_ATTR VkResult VKAPI_CALL spirv_create_graphics_pipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                                                                     const VkGraphicsPipelineCreateInfo *infos,
                                                                     const VkAllocationCallbacks *allocator, VkPipeline *pipelines)
{
    PFN_vkCreateGraphicsPipelines next_fn = (PFN_vkCreateGraphicsPipelines)dtrace_next(device, "vkCreateGraphicsPipelines");
    { static atomic_bool reported; x18_mode_check("vkCreateGraphicsPipelines", &reported); }
    if (spirv_dump_dir())
        for (uint32_t i = 0; i < count; ++i) spirv_log_stages("graphics", i, infos[i].pStages, infos[i].stageCount, infos[i].pNext);
    /* Inline SPIR-V: pass normalized modules for this call. */
    VkGraphicsPipelineCreateInfo *patched = NULL;
    VkShaderModule **temporary = NULL;
    {
        bool inline_code = false;
        for (uint32_t i = 0; i < count && !inline_code; ++i)
            for (uint32_t j = 0; j < infos[i].stageCount && !inline_code; ++j)
                inline_code = infos[i].pStages && infos[i].pStages[j].module == VK_NULL_HANDLE;
        device_record *record = inline_code ? find_device(device) : NULL;
        if (record && record->spirv_fixup && (patched = malloc(count * sizeof(*patched))) &&
            (temporary = calloc(count, sizeof(*temporary)))) {
            memcpy(patched, infos, count * sizeof(*patched));
            for (uint32_t i = 0; i < count; ++i) {
                temporary[i] = calloc(infos[i].stageCount ? infos[i].stageCount : 1, sizeof(VkShaderModule));
                if (temporary[i])
                    patched[i].pStages = spirv_fixed_stages(device, infos[i].pStages, infos[i].stageCount, temporary[i]);
            }
        }
    }
    const bool use_patched = patched && temporary;
    if (serialize_pipelines()) pthread_mutex_lock(&pipeline_compile_lock);
    VkResult result = next_fn ? next_fn(device, cache, count, use_patched ? patched : infos, allocator, pipelines)
                              : VK_ERROR_INITIALIZATION_FAILED;
    if (serialize_pipelines()) pthread_mutex_unlock(&pipeline_compile_lock);
    if (use_patched)
        for (uint32_t i = 0; i < count; ++i) {
            if (temporary[i]) spirv_release_stages(device, infos[i].pStages, patched[i].pStages, infos[i].stageCount, temporary[i]);
            free(temporary[i]);
        }
    free(temporary);
    free(patched);
    if (spirv_dump_dir()) fprintf(stderr, "READY_SPIRV tid=%llu graphics end result=%d\n", (unsigned long long)dtrace_tid(), result);
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL spirv_create_compute_pipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                                                                    const VkComputePipelineCreateInfo *infos,
                                                                    const VkAllocationCallbacks *allocator, VkPipeline *pipelines)
{
    PFN_vkCreateComputePipelines next_fn = (PFN_vkCreateComputePipelines)dtrace_next(device, "vkCreateComputePipelines");
    { static atomic_bool reported; x18_mode_check("vkCreateComputePipelines", &reported); }
    if (spirv_dump_dir())
        for (uint32_t i = 0; i < count; ++i) spirv_log_stages("compute", i, &infos[i].stage, 1, infos[i].pNext);
    /* Inline SPIR-V: pass normalized modules for this call. */
    VkComputePipelineCreateInfo *patched = NULL;
    VkShaderModule *temporary = NULL;
    {
        bool inline_code = false;
        for (uint32_t i = 0; i < count && !inline_code; ++i) inline_code = infos[i].stage.module == VK_NULL_HANDLE;
        device_record *record = inline_code ? find_device(device) : NULL;
        if (record && record->spirv_fixup && (patched = malloc(count * sizeof(*patched))) &&
            (temporary = calloc(count, sizeof(*temporary)))) {
            memcpy(patched, infos, count * sizeof(*patched));
            for (uint32_t i = 0; i < count; ++i) {
                const VkPipelineShaderStageCreateInfo *stage = spirv_fixed_stages(device, &infos[i].stage, 1, &temporary[i]);
                if (stage != &infos[i].stage) { patched[i].stage = *stage; free((void *)stage); }
            }
        }
    }
    const bool use_patched = patched && temporary;
    if (serialize_pipelines()) pthread_mutex_lock(&pipeline_compile_lock);
    VkResult result = next_fn ? next_fn(device, cache, count, use_patched ? patched : infos, allocator, pipelines)
                              : VK_ERROR_INITIALIZATION_FAILED;
    if (serialize_pipelines()) pthread_mutex_unlock(&pipeline_compile_lock);
    if (use_patched) {
        device_record *record = find_device(device);
        PFN_vkDestroyShaderModule destroy =
            record ? (PFN_vkDestroyShaderModule)record->GetDeviceProcAddr(device, "vkDestroyShaderModule") : NULL;
        for (uint32_t i = 0; i < count; ++i)
            if (temporary[i] != VK_NULL_HANDLE && destroy) destroy(device, temporary[i], NULL);
    }
    free(temporary);
    free(patched);
    if (spirv_dump_dir()) fprintf(stderr, "READY_SPIRV tid=%llu compute end result=%d\n", (unsigned long long)dtrace_tid(), result);
    return result;
}

/* ------------------------------------------------------------ GPU passes
 * READY_GPUPASS=<start_s>:<seconds> (with READY_GPUTIME=1): command buffers
 * of the application, on the timed families, that begin recording in that
 * window (seconds from the first timed device) get a GPU timestamp at every
 * pass boundary: before vkCmdBeginRendering, after vkCmdEndRendering, before a
 * barrier outside rendering that follows work, and at the end. Each span
 * between two timestamps counts what it records. Once the GPU has run them:
 * READY_GP_CB id= fam= spans= overflow= t0= t1=        (GPU ticks)
 * READY_GP_SPAN id= i= k=R|C w= h= dr= idr= di= idi= cp= cl= ba= dgc= ticks=
 * so a frame's GPU time splits into passes that can be compared across
 * resolutions and clocks. Off unless set: no command is wrapped. */
#define GP_CHUNK 256u
#define GP_CHUNKS 4096u
#define GP_TABLE 16384u
#define GP_TOMB ((VkCommandBuffer)(uintptr_t)1)
typedef struct {
    char kind;
    uint16_t w, h;
    uint32_t draws, idraws, disp, idisp, copies, clears, barriers, dgc;
} gp_span;
typedef struct {
    VkCommandBuffer cb;
    uint64_t id, begun_ns;
    uint32_t chunk, n, family;
    bool overflow, ended, rendering;
    gp_span spans[GP_CHUNK];
} gp_rec;
static struct {
    int parsed;                                   /* 0 unparsed, 1 on, -1 off */
    uint64_t from_ns, to_ns;
    VkDevice device;
    VkQueryPool pool;
    uint32_t families[2];
    pthread_mutex_t lock;
    atomic_uint live;
    uint64_t next_id;
    uint8_t chunk_used[GP_CHUNKS];
    struct { VkCommandBuffer cb; gp_rec *rec; } recs[GP_TABLE];
    struct { VkCommandBuffer cb; uint32_t family; } cbs[GP_TABLE];
    struct { VkCommandPool pool; uint32_t family; } pools[1024];
    uint32_t pool_count;
    PFN_vkCmdWriteTimestamp WriteTimestamp;
    PFN_vkCmdResetQueryPool ResetQueryPool;
    PFN_vkGetQueryPoolResults GetResults;
    atomic_uint n_pool, n_pool_other, n_alloc, n_alloc_other, n_begin, n_begin_unknown, n_begin_window, n_captured;
    bool reported;
} gp = {.lock = PTHREAD_MUTEX_INITIALIZER, .families = {UINT32_MAX, UINT32_MAX}};

static bool gpupass_enabled(void)
{
    static int on = -1;
    if (on < 0) on = gputime_enabled() && getenv("READY_GPUPASS") && strchr(getenv("READY_GPUPASS"), ':');
    return on;
}

static uint32_t gp_hash(VkCommandBuffer cb) { return (uint32_t)(((uintptr_t)cb >> 4) * 2654435761u) & (GP_TABLE - 1); }

/* Under gp.lock. */
static gp_rec *gp_find(VkCommandBuffer cb)
{
    for (uint32_t i = gp_hash(cb), probes = 0; probes < GP_TABLE; i = (i + 1) & (GP_TABLE - 1), ++probes) {
        if (!gp.recs[i].cb) return NULL;
        if (gp.recs[i].cb == cb) return gp.recs[i].rec;
    }
    return NULL;
}
static bool gp_insert(VkCommandBuffer cb, gp_rec *rec)
{
    for (uint32_t i = gp_hash(cb), probes = 0; probes < GP_TABLE; i = (i + 1) & (GP_TABLE - 1), ++probes)
        if (!gp.recs[i].cb || gp.recs[i].cb == GP_TOMB) { gp.recs[i].cb = cb; gp.recs[i].rec = rec; return true; }
    return false;
}
static void gp_remove(VkCommandBuffer cb)
{
    for (uint32_t i = gp_hash(cb), probes = 0; probes < GP_TABLE; i = (i + 1) & (GP_TABLE - 1), ++probes) {
        if (!gp.recs[i].cb) return;
        if (gp.recs[i].cb == cb) { gp.recs[i].cb = GP_TOMB; gp.recs[i].rec = NULL; return; }
    }
}
static uint32_t gp_family_of(VkCommandBuffer cb)
{
    for (uint32_t i = gp_hash(cb), probes = 0; probes < GP_TABLE; i = (i + 1) & (GP_TABLE - 1), ++probes) {
        if (!gp.cbs[i].cb) return UINT32_MAX;
        if (gp.cbs[i].cb == cb) return gp.cbs[i].family;
    }
    return UINT32_MAX;
}
static void gp_set_family(VkCommandBuffer cb, uint32_t family)
{
    for (uint32_t i = gp_hash(cb), probes = 0; probes < GP_TABLE; i = (i + 1) & (GP_TABLE - 1), ++probes)
        if (!gp.cbs[i].cb || gp.cbs[i].cb == cb) { gp.cbs[i].cb = cb; gp.cbs[i].family = family; return; }
}

static void gp_start(device_record *d)
{
    /* Each new timed device starts over (the first one may be a short-lived probe). */
    if (!gpupass_enabled() || d->device == gp.device) return;
    pthread_mutex_lock(&gp.lock);
    memset(gp.recs, 0, sizeof(gp.recs));
    memset(gp.cbs, 0, sizeof(gp.cbs));
    memset(gp.chunk_used, 0, sizeof(gp.chunk_used));
    gp.pool_count = 0;
    atomic_store(&gp.live, 0);
    gp.reported = false;
    gp.device = VK_NULL_HANDLE;
    pthread_mutex_unlock(&gp.lock);
    gp.parsed = -1;
    const char *spec = getenv("READY_GPUPASS");
    const VkQueryPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                        .queryCount = GP_CHUNK * GP_CHUNKS};
    PFN_vkCreateQueryPool create_pool = (PFN_vkCreateQueryPool)d->GetDeviceProcAddr(d->device, "vkCreateQueryPool");
    gp.WriteTimestamp = (PFN_vkCmdWriteTimestamp)d->GetDeviceProcAddr(d->device, "vkCmdWriteTimestamp");
    gp.ResetQueryPool = (PFN_vkCmdResetQueryPool)d->GetDeviceProcAddr(d->device, "vkCmdResetQueryPool");
    gp.GetResults = (PFN_vkGetQueryPoolResults)d->GetDeviceProcAddr(d->device, "vkGetQueryPoolResults");
    if (!create_pool || !gp.WriteTimestamp || !gp.ResetQueryPool || !gp.GetResults ||
        create_pool(d->device, &info, NULL, &gp.pool) != VK_SUCCESS) {
        fprintf(stderr, "READY_GPUPASS unavailable\n");
        return;
    }
    gp.device = d->device;
    gp.families[0] = gt.family;
    gp.families[1] = gt.xfamily;
    gp.from_ns = gt.window_start_ns + (uint64_t)(atof(spec) * 1e9);
    gp.to_ns = gp.from_ns + (uint64_t)(atof(strchr(spec, ':') + 1) * 1e9);
    gp.parsed = 1;
    fprintf(stderr, "READY_GPUPASS on from_us=%llu to_us=%llu period_ns=%.6f\n", (unsigned long long)(gp.from_ns / 1000),
            (unsigned long long)(gp.to_ns / 1000), gt.period_ns);
}

/* Under gp.lock: print and free a record whose timestamps are all written;
 * with drop, free it anyway (its command buffer is being recorded again). */
static bool gp_harvest(gp_rec *rec, bool drop)
{
    if (!rec->ended && !drop) return false;
    static uint64_t values[2 * GP_CHUNK];
    const uint32_t n = rec->n;
    bool ready = rec->ended && n >= 2 &&
        gp.GetResults(gp.device, gp.pool, rec->chunk * GP_CHUNK, n, sizeof(values), values, 2 * sizeof(uint64_t),
                      VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) == VK_SUCCESS;
    /* A fresh chunk reads as available zeros until the GPU runs the command
     * buffer's reset: wait for non-zero, ordered timestamps. Chunks are never
     * reused, so no value can be left over from another command buffer. */
    for (uint32_t i = 0; ready && i < n; ++i)
        if (!values[2 * i + 1] || !values[2 * i] || (i && values[2 * i] < values[2 * (i - 1)])) ready = false;
    if (!ready && !drop) return false;
    if (ready) {
        fprintf(stderr, "READY_GP_CB id=%llu fam=%u spans=%u overflow=%d t0=%llu t1=%llu\n", (unsigned long long)rec->id,
                rec->family, n - 1, rec->overflow, (unsigned long long)values[0], (unsigned long long)values[2 * (n - 1)]);
        for (uint32_t i = 0; i + 1 < n; ++i) {
            const gp_span *s = &rec->spans[i];
            fprintf(stderr, "READY_GP_SPAN id=%llu i=%u k=%c w=%u h=%u dr=%u idr=%u di=%u idi=%u cp=%u cl=%u ba=%u dgc=%u ticks=%llu\n",
                    (unsigned long long)rec->id, i, s->kind, s->w, s->h, s->draws, s->idraws, s->disp, s->idisp, s->copies,
                    s->clears, s->barriers, s->dgc, (unsigned long long)(values[2 * (i + 1)] - values[2 * i]));
        }
    } else {
        fprintf(stderr, "READY_GP_DROP id=%llu ended=%d spans=%u\n", (unsigned long long)rec->id, rec->ended, n ? n - 1 : 0);
    }
    gp_remove(rec->cb);
    free(rec);
    atomic_fetch_sub(&gp.live, 1);
    return true;
}

static void gp_frame(void)
{
    if (gp.parsed == 1 && !gp.reported && now_ns() > gp.to_ns + UINT64_C(2000000000)) {
        gp.reported = true;
        fprintf(stderr, "READY_GPUPASS counts pools=%u other_device=%u allocs=%u other_device=%u begins=%u unknown_family=%u "
                "in_window=%u captured=%u families=%u/%u known_pools=%u\n", atomic_load(&gp.n_pool), atomic_load(&gp.n_pool_other),
                atomic_load(&gp.n_alloc), atomic_load(&gp.n_alloc_other), atomic_load(&gp.n_begin),
                atomic_load(&gp.n_begin_unknown), atomic_load(&gp.n_begin_window), atomic_load(&gp.n_captured),
                gp.families[0], gp.families[1], gp.pool_count);
    }
    if (gp.parsed != 1 || !atomic_load(&gp.live)) return;
    pthread_mutex_lock(&gp.lock);
    const uint64_t now = now_ns();
    for (uint32_t i = 0; i < GP_TABLE; ++i) {
        gp_rec *rec = gp.recs[i].rec;
        if (!rec || gp.recs[i].cb == GP_TOMB) continue;
        gp_harvest(rec, now - rec->begun_ns > UINT64_C(20000000000));
    }
    pthread_mutex_unlock(&gp.lock);
}

/* Under gp.lock: close the current span with a timestamp and open one of kind. */
static void gp_boundary(gp_rec *rec, VkCommandBuffer cb, char kind, uint32_t w, uint32_t h)
{
    if (rec->overflow) return;
    if (rec->n >= GP_CHUNK - 1) { rec->overflow = true; return; }
    gp.WriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gp.pool, rec->chunk * GP_CHUNK + rec->n);
    rec->spans[rec->n] = (gp_span){.kind = kind, .w = (uint16_t)w, .h = (uint16_t)h};
    ++rec->n;
}
static bool gp_span_has_work(const gp_span *s)
{
    return s->draws || s->idraws || s->disp || s->idisp || s->copies || s->clears || s->dgc;
}

/* Count one command into the open span of cb, if it is captured. */
#define GP_COUNT(cb, field)                                                         \
    do {                                                                            \
        if (atomic_load(&gp.live)) {                                                \
            pthread_mutex_lock(&gp.lock);                                           \
            gp_rec *rec_ = gp_find(cb);                                             \
            if (rec_ && rec_->n && !rec_->overflow) ++rec_->spans[rec_->n - 1].field; \
            pthread_mutex_unlock(&gp.lock);                                         \
        }                                                                           \
    } while (0)

static PFN_vkCreateCommandPool gp_next_create_pool;
static PFN_vkAllocateCommandBuffers gp_next_allocate;
static PFN_vkBeginCommandBuffer gp_next_begin;
static PFN_vkEndCommandBuffer gp_next_end;
static PFN_vkCmdBeginRendering gp_next_begin_rendering, gp_next_begin_rendering_khr;
static PFN_vkCmdEndRendering gp_next_end_rendering, gp_next_end_rendering_khr;
static PFN_vkCmdEndRendering2KHR gp_next_end_rendering2_khr, gp_next_end_rendering2_ext;
static PFN_vkCmdBeginRenderPass gp_next_begin_pass;
static PFN_vkCmdBeginRenderPass2 gp_next_begin_pass2, gp_next_begin_pass2_khr;
static PFN_vkCmdEndRenderPass gp_next_end_pass;
static PFN_vkCmdEndRenderPass2 gp_next_end_pass2, gp_next_end_pass2_khr;
static PFN_vkCmdDraw gp_next_draw;
static PFN_vkCmdDrawIndexed gp_next_draw_indexed;
static PFN_vkCmdDrawIndirect gp_next_draw_indirect;
static PFN_vkCmdDrawIndexedIndirect gp_next_draw_indexed_indirect;
static PFN_vkCmdDrawIndirectCount gp_next_draw_indirect_count, gp_next_draw_indirect_count_khr;
static PFN_vkCmdDrawIndexedIndirectCount gp_next_draw_indexed_indirect_count, gp_next_draw_indexed_indirect_count_khr;
static PFN_vkCmdDispatch gp_next_dispatch;
static PFN_vkCmdDispatchBase gp_next_dispatch_base, gp_next_dispatch_base_khr;
static PFN_vkCmdDispatchIndirect gp_next_dispatch_indirect;
static PFN_vkCmdPipelineBarrier gp_next_barrier;
static PFN_vkCmdPipelineBarrier2 gp_next_barrier2, gp_next_barrier2_khr;
static PFN_vkCmdCopyBuffer gp_next_copy_buffer;
static PFN_vkCmdCopyBuffer2 gp_next_copy_buffer2, gp_next_copy_buffer2_khr;
static PFN_vkCmdCopyImage gp_next_copy_image;
static PFN_vkCmdCopyImage2 gp_next_copy_image2, gp_next_copy_image2_khr;
static PFN_vkCmdCopyBufferToImage gp_next_copy_b2i;
static PFN_vkCmdCopyBufferToImage2 gp_next_copy_b2i2, gp_next_copy_b2i2_khr;
static PFN_vkCmdCopyImageToBuffer gp_next_copy_i2b;
static PFN_vkCmdCopyImageToBuffer2 gp_next_copy_i2b2, gp_next_copy_i2b2_khr;
static PFN_vkCmdFillBuffer gp_next_fill;
static PFN_vkCmdUpdateBuffer gp_next_update;
static PFN_vkCmdClearColorImage gp_next_clear_color;
static PFN_vkCmdClearDepthStencilImage gp_next_clear_ds;
static PFN_vkCmdClearAttachments gp_next_clear_attachments;
static PFN_vkCmdExecuteGeneratedCommandsEXT gp_next_dgc;

static VKAPI_ATTR VkResult VKAPI_CALL gp_create_pool(VkDevice device, const VkCommandPoolCreateInfo *info,
                                                     const VkAllocationCallbacks *allocator, VkCommandPool *pool)
{
    const VkResult result = gp_next_create_pool(device, info, allocator, pool);
    atomic_fetch_add(device == gp.device ? &gp.n_pool : &gp.n_pool_other, 1);
    if (result == VK_SUCCESS && device == gp.device) {
        pthread_mutex_lock(&gp.lock);
        bool stored = false;
        for (uint32_t i = 0; i < gp.pool_count; ++i)
            if (gp.pools[i].pool == *pool) { gp.pools[i].family = info->queueFamilyIndex; stored = true; }
        if (!stored && gp.pool_count < 1024) {
            gp.pools[gp.pool_count].pool = *pool;
            gp.pools[gp.pool_count++].family = info->queueFamilyIndex;
        }
        pthread_mutex_unlock(&gp.lock);
    }
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL gp_allocate(VkDevice device, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *cbs)
{
    const VkResult result = gp_next_allocate(device, info, cbs);
    atomic_fetch_add(device == gp.device ? &gp.n_alloc : &gp.n_alloc_other, 1);
    if (result == VK_SUCCESS && device == gp.device) {
        pthread_mutex_lock(&gp.lock);
        uint32_t family = UINT32_MAX;
        for (uint32_t i = 0; i < gp.pool_count; ++i) if (gp.pools[i].pool == info->commandPool) family = gp.pools[i].family;
        const bool primary = info->level == VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        for (uint32_t i = 0; i < info->commandBufferCount; ++i) gp_set_family(cbs[i], primary ? family : UINT32_MAX);
        pthread_mutex_unlock(&gp.lock);
    }
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL gp_begin(VkCommandBuffer cb, const VkCommandBufferBeginInfo *info)
{
    const VkResult result = gp_next_begin(cb, info);
    if (result != VK_SUCCESS || gp.parsed != 1) return result;
    const uint64_t now = now_ns();
    pthread_mutex_lock(&gp.lock);
    gp_rec *old = gp_find(cb);
    if (old) gp_harvest(old, true);
    const uint32_t family = gp_family_of(cb);
    atomic_fetch_add(&gp.n_begin, 1);
    if (family == UINT32_MAX) atomic_fetch_add(&gp.n_begin_unknown, 1);
    if (now >= gp.from_ns && now < gp.to_ns) atomic_fetch_add(&gp.n_begin_window, 1);
    gp_rec *rec = NULL;
    if (now >= gp.from_ns && now < gp.to_ns && family != UINT32_MAX &&
        (family == gp.families[0] || family == gp.families[1])) {
        for (uint32_t c = 0; c < GP_CHUNKS; ++c) {
            if (gp.chunk_used[c]) continue;
            rec = calloc(1, sizeof(*rec));
            if (!rec) break;
            gp.chunk_used[c] = 1;
            rec->cb = cb;
            rec->chunk = c;
            rec->family = family;
            rec->id = ++gp.next_id;
            rec->begun_ns = now;
            if (!gp_insert(cb, rec)) { gp.chunk_used[c] = 0; free(rec); rec = NULL; break; }
            atomic_fetch_add(&gp.live, 1);
            atomic_fetch_add(&gp.n_captured, 1);
            break;
        }
    }
    if (rec) {
        gp.ResetQueryPool(cb, gp.pool, rec->chunk * GP_CHUNK, GP_CHUNK);
        gp_boundary(rec, cb, 'C', 0, 0);
    }
    pthread_mutex_unlock(&gp.lock);
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL gp_end(VkCommandBuffer cb)
{
    if (atomic_load(&gp.live)) {
        pthread_mutex_lock(&gp.lock);
        gp_rec *rec = gp_find(cb);
        if (rec && !rec->ended) {
            if (rec->n < GP_CHUNK) {
                gp.WriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gp.pool, rec->chunk * GP_CHUNK + rec->n);
                ++rec->n;
            }
            rec->ended = true;
        }
        pthread_mutex_unlock(&gp.lock);
    }
    return gp_next_end(cb);
}

static void gp_rendering_begins(VkCommandBuffer cb, uint32_t w, uint32_t h)
{
    if (!atomic_load(&gp.live)) return;
    pthread_mutex_lock(&gp.lock);
    gp_rec *rec = gp_find(cb);
    if (rec) { gp_boundary(rec, cb, 'R', w, h); rec->rendering = true; }
    pthread_mutex_unlock(&gp.lock);
}
static void gp_rendering_ended(VkCommandBuffer cb)
{
    if (!atomic_load(&gp.live)) return;
    pthread_mutex_lock(&gp.lock);
    gp_rec *rec = gp_find(cb);
    if (rec) { gp_boundary(rec, cb, 'C', 0, 0); rec->rendering = false; }
    pthread_mutex_unlock(&gp.lock);
}
static void gp_barrier(VkCommandBuffer cb)
{
    if (!atomic_load(&gp.live)) return;
    pthread_mutex_lock(&gp.lock);
    gp_rec *rec = gp_find(cb);
    if (rec && rec->n && !rec->overflow) {
        if (!rec->rendering && gp_span_has_work(&rec->spans[rec->n - 1])) gp_boundary(rec, cb, 'C', 0, 0);
        if (rec->n && !rec->overflow) ++rec->spans[rec->n - 1].barriers;
    }
    pthread_mutex_unlock(&gp.lock);
}

static VKAPI_ATTR void VKAPI_CALL gp_begin_rendering(VkCommandBuffer cb, const VkRenderingInfo *info)
{
    gp_rendering_begins(cb, info->renderArea.extent.width, info->renderArea.extent.height);
    gp_next_begin_rendering(cb, info);
}
static VKAPI_ATTR void VKAPI_CALL gp_begin_rendering_khr(VkCommandBuffer cb, const VkRenderingInfo *info)
{
    gp_rendering_begins(cb, info->renderArea.extent.width, info->renderArea.extent.height);
    gp_next_begin_rendering_khr(cb, info);
}
static VKAPI_ATTR void VKAPI_CALL gp_end_rendering(VkCommandBuffer cb) { gp_next_end_rendering(cb); gp_rendering_ended(cb); }
static VKAPI_ATTR void VKAPI_CALL gp_end_rendering_khr(VkCommandBuffer cb) { gp_next_end_rendering_khr(cb); gp_rendering_ended(cb); }
static VKAPI_ATTR void VKAPI_CALL gp_end_rendering2_khr(VkCommandBuffer cb, const VkRenderingEndInfoKHR *info)
{
    gp_next_end_rendering2_khr(cb, info);
    gp_rendering_ended(cb);
}
static VKAPI_ATTR void VKAPI_CALL gp_end_rendering2_ext(VkCommandBuffer cb, const VkRenderingEndInfoKHR *info)
{
    gp_next_end_rendering2_ext(cb, info);
    gp_rendering_ended(cb);
}
static VKAPI_ATTR void VKAPI_CALL gp_begin_pass(VkCommandBuffer cb, const VkRenderPassBeginInfo *info, VkSubpassContents contents)
{
    gp_rendering_begins(cb, info->renderArea.extent.width, info->renderArea.extent.height);
    gp_next_begin_pass(cb, info, contents);
}
static VKAPI_ATTR void VKAPI_CALL gp_begin_pass2(VkCommandBuffer cb, const VkRenderPassBeginInfo *info, const VkSubpassBeginInfo *sub)
{
    gp_rendering_begins(cb, info->renderArea.extent.width, info->renderArea.extent.height);
    gp_next_begin_pass2(cb, info, sub);
}
static VKAPI_ATTR void VKAPI_CALL gp_begin_pass2_khr(VkCommandBuffer cb, const VkRenderPassBeginInfo *info, const VkSubpassBeginInfo *sub)
{
    gp_rendering_begins(cb, info->renderArea.extent.width, info->renderArea.extent.height);
    gp_next_begin_pass2_khr(cb, info, sub);
}
static VKAPI_ATTR void VKAPI_CALL gp_end_pass(VkCommandBuffer cb) { gp_next_end_pass(cb); gp_rendering_ended(cb); }
static VKAPI_ATTR void VKAPI_CALL gp_end_pass2(VkCommandBuffer cb, const VkSubpassEndInfo *info)
{
    gp_next_end_pass2(cb, info);
    gp_rendering_ended(cb);
}
static VKAPI_ATTR void VKAPI_CALL gp_end_pass2_khr(VkCommandBuffer cb, const VkSubpassEndInfo *info)
{
    gp_next_end_pass2_khr(cb, info);
    gp_rendering_ended(cb);
}

static VKAPI_ATTR void VKAPI_CALL gp_draw(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{ GP_COUNT(cb, draws); gp_next_draw(cb, a, b, c, d); }
static VKAPI_ATTR void VKAPI_CALL gp_draw_indexed(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e)
{ GP_COUNT(cb, draws); gp_next_draw_indexed(cb, a, b, c, d, e); }
static VKAPI_ATTR void VKAPI_CALL gp_draw_indirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{ GP_COUNT(cb, idraws); gp_next_draw_indirect(cb, b, o, n, s); }
static VKAPI_ATTR void VKAPI_CALL gp_draw_indexed_indirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{ GP_COUNT(cb, idraws); gp_next_draw_indexed_indirect(cb, b, o, n, s); }
static VKAPI_ATTR void VKAPI_CALL gp_draw_indirect_count(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf,
                                                         VkDeviceSize co, uint32_t m, uint32_t s)
{ GP_COUNT(cb, idraws); gp_next_draw_indirect_count(cb, b, o, cbuf, co, m, s); }
static VKAPI_ATTR void VKAPI_CALL gp_draw_indirect_count_khr(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf,
                                                             VkDeviceSize co, uint32_t m, uint32_t s)
{ GP_COUNT(cb, idraws); gp_next_draw_indirect_count_khr(cb, b, o, cbuf, co, m, s); }
static VKAPI_ATTR void VKAPI_CALL gp_draw_indexed_indirect_count(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf,
                                                                 VkDeviceSize co, uint32_t m, uint32_t s)
{ GP_COUNT(cb, idraws); gp_next_draw_indexed_indirect_count(cb, b, o, cbuf, co, m, s); }
static VKAPI_ATTR void VKAPI_CALL gp_draw_indexed_indirect_count_khr(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf,
                                                                     VkDeviceSize co, uint32_t m, uint32_t s)
{ GP_COUNT(cb, idraws); gp_next_draw_indexed_indirect_count_khr(cb, b, o, cbuf, co, m, s); }
static VKAPI_ATTR void VKAPI_CALL gp_dispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z)
{ GP_COUNT(cb, disp); gp_next_dispatch(cb, x, y, z); }
static VKAPI_ATTR void VKAPI_CALL gp_dispatch_base(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t x, uint32_t y,
                                                   uint32_t z)
{ GP_COUNT(cb, disp); gp_next_dispatch_base(cb, a, b, c, x, y, z); }
static VKAPI_ATTR void VKAPI_CALL gp_dispatch_base_khr(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t x,
                                                       uint32_t y, uint32_t z)
{ GP_COUNT(cb, disp); gp_next_dispatch_base_khr(cb, a, b, c, x, y, z); }
static VKAPI_ATTR void VKAPI_CALL gp_dispatch_indirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o)
{ GP_COUNT(cb, idisp); gp_next_dispatch_indirect(cb, b, o); }
static VKAPI_ATTR void VKAPI_CALL gp_pipeline_barrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d,
                                                      VkDependencyFlags f, uint32_t mc, const VkMemoryBarrier *m, uint32_t bc,
                                                      const VkBufferMemoryBarrier *b, uint32_t ic, const VkImageMemoryBarrier *i)
{ gp_barrier(cb); gp_next_barrier(cb, s, d, f, mc, m, bc, b, ic, i); }
static VKAPI_ATTR void VKAPI_CALL gp_pipeline_barrier2(VkCommandBuffer cb, const VkDependencyInfo *info)
{ gp_barrier(cb); gp_next_barrier2(cb, info); }
static VKAPI_ATTR void VKAPI_CALL gp_pipeline_barrier2_khr(VkCommandBuffer cb, const VkDependencyInfo *info)
{ gp_barrier(cb); gp_next_barrier2_khr(cb, info); }
static VKAPI_ATTR void VKAPI_CALL gp_copy_buffer(VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy *r)
{ GP_COUNT(cb, copies); gp_next_copy_buffer(cb, s, d, n, r); }
static VKAPI_ATTR void VKAPI_CALL gp_copy_buffer2(VkCommandBuffer cb, const VkCopyBufferInfo2 *i)
{ GP_COUNT(cb, copies); gp_next_copy_buffer2(cb, i); }
static VKAPI_ATTR void VKAPI_CALL gp_copy_buffer2_khr(VkCommandBuffer cb, const VkCopyBufferInfo2 *i)
{ GP_COUNT(cb, copies); gp_next_copy_buffer2_khr(cb, i); }
static VKAPI_ATTR void VKAPI_CALL gp_copy_image(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl,
                                                uint32_t n, const VkImageCopy *r)
{ GP_COUNT(cb, copies); gp_next_copy_image(cb, s, sl, d, dl, n, r); }
static VKAPI_ATTR void VKAPI_CALL gp_copy_image2(VkCommandBuffer cb, const VkCopyImageInfo2 *i)
{ GP_COUNT(cb, copies); gp_next_copy_image2(cb, i); }
static VKAPI_ATTR void VKAPI_CALL gp_copy_image2_khr(VkCommandBuffer cb, const VkCopyImageInfo2 *i)
{ GP_COUNT(cb, copies); gp_next_copy_image2_khr(cb, i); }
static VKAPI_ATTR void VKAPI_CALL gp_copy_b2i(VkCommandBuffer cb, VkBuffer s, VkImage d, VkImageLayout l, uint32_t n,
                                              const VkBufferImageCopy *r)
{ GP_COUNT(cb, copies); gp_next_copy_b2i(cb, s, d, l, n, r); }
static VKAPI_ATTR void VKAPI_CALL gp_copy_b2i2(VkCommandBuffer cb, const VkCopyBufferToImageInfo2 *i)
{ GP_COUNT(cb, copies); gp_next_copy_b2i2(cb, i); }
static VKAPI_ATTR void VKAPI_CALL gp_copy_b2i2_khr(VkCommandBuffer cb, const VkCopyBufferToImageInfo2 *i)
{ GP_COUNT(cb, copies); gp_next_copy_b2i2_khr(cb, i); }
static VKAPI_ATTR void VKAPI_CALL gp_copy_i2b(VkCommandBuffer cb, VkImage s, VkImageLayout l, VkBuffer d, uint32_t n,
                                              const VkBufferImageCopy *r)
{ GP_COUNT(cb, copies); gp_next_copy_i2b(cb, s, l, d, n, r); }
static VKAPI_ATTR void VKAPI_CALL gp_copy_i2b2(VkCommandBuffer cb, const VkCopyImageToBufferInfo2 *i)
{ GP_COUNT(cb, copies); gp_next_copy_i2b2(cb, i); }
static VKAPI_ATTR void VKAPI_CALL gp_copy_i2b2_khr(VkCommandBuffer cb, const VkCopyImageToBufferInfo2 *i)
{ GP_COUNT(cb, copies); gp_next_copy_i2b2_khr(cb, i); }
static VKAPI_ATTR void VKAPI_CALL gp_fill(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkDeviceSize s, uint32_t v)
{ GP_COUNT(cb, copies); gp_next_fill(cb, b, o, s, v); }
static VKAPI_ATTR void VKAPI_CALL gp_update(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkDeviceSize s, const void *p)
{ GP_COUNT(cb, copies); gp_next_update(cb, b, o, s, p); }
static VKAPI_ATTR void VKAPI_CALL gp_clear_color(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue *c,
                                                 uint32_t n, const VkImageSubresourceRange *r)
{ GP_COUNT(cb, clears); gp_next_clear_color(cb, i, l, c, n, r); }
static VKAPI_ATTR void VKAPI_CALL gp_clear_ds(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearDepthStencilValue *c,
                                              uint32_t n, const VkImageSubresourceRange *r)
{ GP_COUNT(cb, clears); gp_next_clear_ds(cb, i, l, c, n, r); }
static VKAPI_ATTR void VKAPI_CALL gp_clear_attachments(VkCommandBuffer cb, uint32_t n, const VkClearAttachment *a, uint32_t rc,
                                                       const VkClearRect *r)
{ GP_COUNT(cb, clears); gp_next_clear_attachments(cb, n, a, rc, r); }
static VKAPI_ATTR void VKAPI_CALL gp_execute_generated(VkCommandBuffer cb, VkBool32 pre, const VkGeneratedCommandsInfoEXT *info)
{ GP_COUNT(cb, dgc); gp_next_dgc(cb, pre, info); }

/* The wrapper for name, with its next function stored; NULL when not wrapped. */
static PFN_vkVoidFunction gp_function(device_record *record, VkDevice device, const char *name)
{
    if (!gpupass_enabled() || !record) return NULL;
#define GP_ENTRY(vkname, wrapper, slot) {vkname, (PFN_vkVoidFunction)wrapper, (PFN_vkVoidFunction *)&slot}
    static const struct { const char *name; PFN_vkVoidFunction wrapper; PFN_vkVoidFunction *next; } table[] = {
        GP_ENTRY("vkCreateCommandPool", gp_create_pool, gp_next_create_pool),
        GP_ENTRY("vkAllocateCommandBuffers", gp_allocate, gp_next_allocate),
        GP_ENTRY("vkBeginCommandBuffer", gp_begin, gp_next_begin),
        GP_ENTRY("vkEndCommandBuffer", gp_end, gp_next_end),
        GP_ENTRY("vkCmdBeginRendering", gp_begin_rendering, gp_next_begin_rendering),
        GP_ENTRY("vkCmdBeginRenderingKHR", gp_begin_rendering_khr, gp_next_begin_rendering_khr),
        GP_ENTRY("vkCmdEndRendering", gp_end_rendering, gp_next_end_rendering),
        GP_ENTRY("vkCmdEndRenderingKHR", gp_end_rendering_khr, gp_next_end_rendering_khr),
        GP_ENTRY("vkCmdEndRendering2KHR", gp_end_rendering2_khr, gp_next_end_rendering2_khr),
        GP_ENTRY("vkCmdEndRendering2EXT", gp_end_rendering2_ext, gp_next_end_rendering2_ext),
        GP_ENTRY("vkCmdBeginRenderPass", gp_begin_pass, gp_next_begin_pass),
        GP_ENTRY("vkCmdBeginRenderPass2", gp_begin_pass2, gp_next_begin_pass2),
        GP_ENTRY("vkCmdBeginRenderPass2KHR", gp_begin_pass2_khr, gp_next_begin_pass2_khr),
        GP_ENTRY("vkCmdEndRenderPass", gp_end_pass, gp_next_end_pass),
        GP_ENTRY("vkCmdEndRenderPass2", gp_end_pass2, gp_next_end_pass2),
        GP_ENTRY("vkCmdEndRenderPass2KHR", gp_end_pass2_khr, gp_next_end_pass2_khr),
        GP_ENTRY("vkCmdDraw", gp_draw, gp_next_draw),
        GP_ENTRY("vkCmdDrawIndexed", gp_draw_indexed, gp_next_draw_indexed),
        GP_ENTRY("vkCmdDrawIndirect", gp_draw_indirect, gp_next_draw_indirect),
        GP_ENTRY("vkCmdDrawIndexedIndirect", gp_draw_indexed_indirect, gp_next_draw_indexed_indirect),
        GP_ENTRY("vkCmdDrawIndirectCount", gp_draw_indirect_count, gp_next_draw_indirect_count),
        GP_ENTRY("vkCmdDrawIndirectCountKHR", gp_draw_indirect_count_khr, gp_next_draw_indirect_count_khr),
        GP_ENTRY("vkCmdDrawIndexedIndirectCount", gp_draw_indexed_indirect_count, gp_next_draw_indexed_indirect_count),
        GP_ENTRY("vkCmdDrawIndexedIndirectCountKHR", gp_draw_indexed_indirect_count_khr, gp_next_draw_indexed_indirect_count_khr),
        GP_ENTRY("vkCmdDispatch", gp_dispatch, gp_next_dispatch),
        GP_ENTRY("vkCmdDispatchBase", gp_dispatch_base, gp_next_dispatch_base),
        GP_ENTRY("vkCmdDispatchBaseKHR", gp_dispatch_base_khr, gp_next_dispatch_base_khr),
        GP_ENTRY("vkCmdDispatchIndirect", gp_dispatch_indirect, gp_next_dispatch_indirect),
        GP_ENTRY("vkCmdPipelineBarrier", gp_pipeline_barrier, gp_next_barrier),
        GP_ENTRY("vkCmdPipelineBarrier2", gp_pipeline_barrier2, gp_next_barrier2),
        GP_ENTRY("vkCmdPipelineBarrier2KHR", gp_pipeline_barrier2_khr, gp_next_barrier2_khr),
        GP_ENTRY("vkCmdCopyBuffer", gp_copy_buffer, gp_next_copy_buffer),
        GP_ENTRY("vkCmdCopyBuffer2", gp_copy_buffer2, gp_next_copy_buffer2),
        GP_ENTRY("vkCmdCopyBuffer2KHR", gp_copy_buffer2_khr, gp_next_copy_buffer2_khr),
        GP_ENTRY("vkCmdCopyImage", gp_copy_image, gp_next_copy_image),
        GP_ENTRY("vkCmdCopyImage2", gp_copy_image2, gp_next_copy_image2),
        GP_ENTRY("vkCmdCopyImage2KHR", gp_copy_image2_khr, gp_next_copy_image2_khr),
        GP_ENTRY("vkCmdCopyBufferToImage", gp_copy_b2i, gp_next_copy_b2i),
        GP_ENTRY("vkCmdCopyBufferToImage2", gp_copy_b2i2, gp_next_copy_b2i2),
        GP_ENTRY("vkCmdCopyBufferToImage2KHR", gp_copy_b2i2_khr, gp_next_copy_b2i2_khr),
        GP_ENTRY("vkCmdCopyImageToBuffer", gp_copy_i2b, gp_next_copy_i2b),
        GP_ENTRY("vkCmdCopyImageToBuffer2", gp_copy_i2b2, gp_next_copy_i2b2),
        GP_ENTRY("vkCmdCopyImageToBuffer2KHR", gp_copy_i2b2_khr, gp_next_copy_i2b2_khr),
        GP_ENTRY("vkCmdFillBuffer", gp_fill, gp_next_fill),
        GP_ENTRY("vkCmdUpdateBuffer", gp_update, gp_next_update),
        GP_ENTRY("vkCmdClearColorImage", gp_clear_color, gp_next_clear_color),
        GP_ENTRY("vkCmdClearDepthStencilImage", gp_clear_ds, gp_next_clear_ds),
        GP_ENTRY("vkCmdClearAttachments", gp_clear_attachments, gp_next_clear_attachments),
        GP_ENTRY("vkCmdExecuteGeneratedCommandsEXT", gp_execute_generated, gp_next_dgc),
    };
#undef GP_ENTRY
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        if (strcmp(name, table[i].name)) continue;
        const PFN_vkVoidFunction next_function = record->GetDeviceProcAddr(device, name);
        if (!next_function) return NULL;
        *table[i].next = next_function;
        return table[i].wrapper;
    }
    return NULL;
}

static PFN_vkVoidFunction device_function(const char *name)
{
    static const struct { const char *name; PFN_vkVoidFunction function; } table[] = {
        {"vkDestroyDevice", (PFN_vkVoidFunction)destroy_device},
        {"vkCreateSwapchainKHR", (PFN_vkVoidFunction)create_swapchain},
        {"vkDestroySwapchainKHR", (PFN_vkVoidFunction)destroy_swapchain},
        {"vkGetSwapchainImagesKHR", (PFN_vkVoidFunction)swapchain_images},
        {"vkAcquireNextImageKHR", (PFN_vkVoidFunction)acquire_image},
        {"vkAcquireNextImage2KHR", (PFN_vkVoidFunction)acquire_image2},
        {"vkQueuePresentKHR", (PFN_vkVoidFunction)queue_present},
        {"vkReleaseSwapchainImagesEXT", (PFN_vkVoidFunction)release_swapchain_images},
        {"vkReleaseSwapchainImagesKHR", (PFN_vkVoidFunction)release_swapchain_images},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i)
        if (!strcmp(name, table[i].name)) return table[i].function;
    if (gputime_enabled()) {
        if (!strcmp(name, "vkGetDeviceQueue")) return (PFN_vkVoidFunction)gt_get_device_queue;
        if (!strcmp(name, "vkGetDeviceQueue2")) return (PFN_vkVoidFunction)gt_get_device_queue2;
        if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)gt_queue_submit;
        if (!strcmp(name, "vkQueueSubmit2") || !strcmp(name, "vkQueueSubmit2KHR")) return (PFN_vkVoidFunction)gt_queue_submit2;
    }
    if (subtrace_wanted() && (!strcmp(name, "vkWaitSemaphores") || !strcmp(name, "vkWaitSemaphoresKHR")))
        return (PFN_vkVoidFunction)st_wait_semaphores;
    if (dtrace_enabled()) {
        if (!strcmp(name, "vkDeviceWaitIdle")) return (PFN_vkVoidFunction)dt_device_wait_idle;
        if (!strcmp(name, "vkQueueWaitIdle")) return (PFN_vkVoidFunction)dt_queue_wait_idle;
        if (!strcmp(name, "vkWaitForFences")) return (PFN_vkVoidFunction)dt_wait_for_fences;
        if (!strcmp(name, "vkWaitSemaphores") || !strcmp(name, "vkWaitSemaphoresKHR")) return (PFN_vkVoidFunction)dt_wait_semaphores;
    }
    /* Shader creation goes through the SPIR-V normalization (per device). */
    if (!strcmp(name, "vkCreateShaderModule")) return (PFN_vkVoidFunction)spirv_create_shader_module;
    if (!strcmp(name, "vkCreateGraphicsPipelines")) return (PFN_vkVoidFunction)spirv_create_graphics_pipelines;
    if (!strcmp(name, "vkCreateComputePipelines")) return (PFN_vkVoidFunction)spirv_create_compute_pipelines;
    if (memstats_enabled()) {
        if (!strcmp(name, "vkAllocateMemory")) return (PFN_vkVoidFunction)allocate_memory;
        if (!strcmp(name, "vkFreeMemory")) return (PFN_vkVoidFunction)free_memory;
        if (!strcmp(name, "vkMapMemory")) return (PFN_vkVoidFunction)map_memory;
        if (!strcmp(name, "vkUnmapMemory")) return (PFN_vkVoidFunction)unmap_memory;
    }
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get_device_proc_addr(VkDevice device, const char *name);

static PFN_vkVoidFunction present_device_proc(VkDevice device, const char *name)
{
    if (!name) return NULL;
    PFN_vkVoidFunction ours = device_function(name);
    if (ours) return find_device(device) || !strcmp(name, "vkDestroyDevice") ? ours : NULL;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)get_device_proc_addr;
    device_record *record = find_device(device);
    PFN_vkVoidFunction pass = gp_function(record, device, name);
    if (pass) return pass;
    if (record && strip_submit_ids_wanted() && !subtrace_wanted()) {
        if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)ls_queue_submit;
        if ((!strcmp(name, "vkQueueSubmit2") || !strcmp(name, "vkQueueSubmit2KHR")) && record->QueueSubmit2)
            return (PFN_vkVoidFunction)ls_queue_submit2;
    }
    if (record && subtrace_wanted()) {
        if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)st_queue_submit;
        if ((!strcmp(name, "vkQueueSubmit2") || !strcmp(name, "vkQueueSubmit2KHR")) && record->QueueSubmit2)
            return (PFN_vkVoidFunction)st_queue_submit2;
    }
    if (record && record->anti_lag && !strcmp(name, "vkAntiLagUpdateAMD")) return (PFN_vkVoidFunction)anti_lag_update;
    if (record && !strcmp(name, "vkDeviceWaitIdle")) return (PFN_vkVoidFunction)stream_device_wait_idle;
    if (record && (record->queue_shared || record->compute_shared)) {
        if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)sq_queue_submit;
        if ((!strcmp(name, "vkQueueSubmit2") || !strcmp(name, "vkQueueSubmit2KHR")) && record->QueueSubmit2)
            return (PFN_vkVoidFunction)sq_queue_submit2;
        if (!strcmp(name, "vkQueueBindSparse") && record->QueueBindSparse) return (PFN_vkVoidFunction)sq_queue_bind_sparse;
        if (!strcmp(name, "vkQueueWaitIdle") && record->QueueWaitIdle) return (PFN_vkVoidFunction)sq_queue_wait_idle;
    }
    if (!strcmp(name, "vkSetHdrMetadataEXT") && record)
        return record->GetDeviceProcAddr(device, name) ? (PFN_vkVoidFunction)set_hdr_metadata : NULL;
    if (record && record->GetDeviceProcAddr(device, name)) {
        static const struct { const char *name; PFN_vkVoidFunction function; } timing_table[] = {
            {"vkSetSwapchainPresentTimingQueueSizeEXT", (PFN_vkVoidFunction)set_present_timing_queue_size},
            {"vkGetSwapchainTimingPropertiesEXT", (PFN_vkVoidFunction)get_swapchain_timing_properties},
            {"vkGetSwapchainTimeDomainPropertiesEXT", (PFN_vkVoidFunction)get_swapchain_time_domain_properties},
            {"vkGetPastPresentationTimingEXT", (PFN_vkVoidFunction)get_past_presentation_timing},
            {"vkGetRefreshCycleDurationGOOGLE", (PFN_vkVoidFunction)get_refresh_cycle_duration},
            {"vkGetPastPresentationTimingGOOGLE", (PFN_vkVoidFunction)get_past_presentation_timing_google},
            {"vkGetSwapchainCounterEXT", (PFN_vkVoidFunction)get_swapchain_counter},
            {"vkGetSwapchainStatusKHR", (PFN_vkVoidFunction)get_swapchain_status},
            {"vkSetLocalDimmingAMD", (PFN_vkVoidFunction)set_local_dimming},
            {"vkGetCalibratedTimestampsKHR", (PFN_vkVoidFunction)calibrated_timestamps_khr},
            {"vkGetCalibratedTimestampsEXT", (PFN_vkVoidFunction)calibrated_timestamps_ext},
        };
        for (size_t t = 0; t < sizeof(timing_table) / sizeof(timing_table[0]); ++t)
            if (!strcmp(name, timing_table[t].name)) return timing_table[t].function;
        if (!strcmp(name, "vkSetLatencySleepModeNV")) return (PFN_vkVoidFunction)set_latency_sleep_mode;
        if (!strcmp(name, "vkLatencySleepNV")) return (PFN_vkVoidFunction)latency_sleep;
        if (!strcmp(name, "vkSetLatencyMarkerNV")) return (PFN_vkVoidFunction)set_latency_marker;
        if (!strcmp(name, "vkGetLatencyTimingsNV")) return (PFN_vkVoidFunction)get_latency_timings;
    }
    if (!strcmp(name, "vkWaitForPresentKHR") && record)
        return record->GetDeviceProcAddr(device, name) ? (PFN_vkVoidFunction)wait_for_present : NULL;
    if (!strcmp(name, "vkWaitForPresent2KHR") && record)
        return record->GetDeviceProcAddr(device, name) ? (PFN_vkVoidFunction)wait_for_present2 : NULL;
    return record ? record->GetDeviceProcAddr(device, name) : next.next_device(device, name);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get_device_proc_addr(VkDevice device, const char *name)
{
    return ready_upload_device_proc(device, name, present_device_proc(device, name));
}

/* ------------------------------------------------------ BAR memory policy
 * CPU writes into VRAM through the BAR are slow here: the aperture is Device
 * memory reached over Thunderbolt, so every store (and every piece of an
 * unaligned one) is its own small PCIe write. Applications put their
 * CPU-written data (uniforms, dynamic vertices, staging) in
 * DEVICE_LOCAL|HOST_VISIBLE memory when offered; hide host visibility of
 * device-local types from the application so that data lives in system
 * memory, written by the CPU at full speed and read by the GPU with DMA.
 * On by default; READY_HIDE_BAR_MEMORY=0 turns it off. The layer's own calls
 * are unaffected. A driver that offers no such memory type (NVIDIA's ARM64
 * build by default) is not affected at all. */
static PFN_vkGetPhysicalDeviceMemoryProperties app_next_memory;
static PFN_vkGetPhysicalDeviceMemoryProperties2 app_next_memory2;
static PFN_vkGetPhysicalDeviceProperties app_next_properties;
static void app_strip_bar(VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties *properties)
{
    /* Measured on a Vega 64 over Thunderbolt (CPU writes into its BAR reach
     * 0.09 GB/s, system memory 50 GB/s): Cyberpunk 27.2 -> 37.9 fps with the
     * GPU busy 98% of the frame instead of 73%. Wild Life Extreme, which is
     * GPU-bound, 70.6 -> 71.8. */
    (void)physical;
    static atomic_bool reported;
    const char *setting = getenv("READY_HIDE_BAR_MEMORY");
    if (setting && setting[0] == '0') return;
    unsigned hidden = ready_vulkan_hide_bar(properties);
    if (!atomic_exchange(&reported, true))
        fprintf(stderr, "READY_PRESENT bar_memory hidden_types=%u (CPU-written data goes to system memory)\n", hidden);
}
static VKAPI_ATTR void VKAPI_CALL app_memory(VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties *out)
{
    app_next_memory(physical, out);
    app_strip_bar(physical, out);
}
static VKAPI_ATTR void VKAPI_CALL app_memory2(VkPhysicalDevice physical, VkPhysicalDeviceMemoryProperties2 *out)
{
    app_next_memory2(physical, out);
    app_strip_bar(physical, &out->memoryProperties);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get_instance_proc_addr(VkInstance instance, const char *name)
{
    if (!name) return NULL;
    static const struct { const char *name; PFN_vkVoidFunction function; } table[] = {
        {"vkGetInstanceProcAddr", (PFN_vkVoidFunction)get_instance_proc_addr},
        {"vkEnumerateInstanceExtensionProperties", (PFN_vkVoidFunction)enumerate_instance_extensions},
        {"vkCreateInstance", (PFN_vkVoidFunction)create_instance},
        {"vkDestroyInstance", (PFN_vkVoidFunction)destroy_instance},
        {"vkGetDeviceProcAddr", (PFN_vkVoidFunction)get_device_proc_addr},
        {"vkEnumerateDeviceExtensionProperties", (PFN_vkVoidFunction)enumerate_device_extensions},
        {"vkCreateDevice", (PFN_vkVoidFunction)create_device},
        {"vkCreateMetalSurfaceEXT", (PFN_vkVoidFunction)create_metal_surface},
        {"vkCreateMacOSSurfaceMVK", (PFN_vkVoidFunction)create_macos_surface},
        {"vkDestroySurfaceKHR", (PFN_vkVoidFunction)destroy_surface},
        {"vkGetPhysicalDeviceSurfaceSupportKHR", (PFN_vkVoidFunction)surface_support},
        {"vkGetPhysicalDeviceSurfaceCapabilitiesKHR", (PFN_vkVoidFunction)surface_capabilities},
        {"vkGetPhysicalDeviceSurfaceCapabilities2KHR", (PFN_vkVoidFunction)surface_capabilities2},
        {"vkGetPhysicalDeviceSurfaceFormatsKHR", (PFN_vkVoidFunction)surface_formats},
        {"vkGetPhysicalDeviceSurfaceFormats2KHR", (PFN_vkVoidFunction)surface_formats2},
        {"vkGetPhysicalDeviceSurfacePresentModesKHR", (PFN_vkVoidFunction)surface_present_modes},
        {"vkGetPhysicalDevicePresentRectanglesKHR", (PFN_vkVoidFunction)present_rectangles},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i)
        if (!strcmp(name, table[i].name)) return table[i].function;
    if (instance && (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties") ||
                     !strcmp(name, "vkGetPhysicalDeviceMemoryProperties2") ||
                     !strcmp(name, "vkGetPhysicalDeviceMemoryProperties2KHR"))) {
        PFN_vkVoidFunction function = next.next_instance(instance, name);
        if (!function) return NULL;
        if (!app_next_properties)
            app_next_properties = (PFN_vkGetPhysicalDeviceProperties)next.next_instance(instance, "vkGetPhysicalDeviceProperties");
        if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties")) {
            app_next_memory = (PFN_vkGetPhysicalDeviceMemoryProperties)function;
            return (PFN_vkVoidFunction)app_memory;
        }
        app_next_memory2 = (PFN_vkGetPhysicalDeviceMemoryProperties2)function;
        return (PFN_vkVoidFunction)app_memory2;
    }
    PFN_vkVoidFunction ours = device_function(name);
    if (!instance) return next.next_instance(instance, name);
    uint32_t slot = 0;
    pthread_mutex_lock(&lock);
    for (instance_record *record = instances; record; record = record->next)
        if (record->instance == instance) { slot = record->upload_slot; break; }
    pthread_mutex_unlock(&lock);
    return ready_upload_instance_proc(slot, name, ours ? ours : next.next_instance(instance, name));
}

VkResult ready_vulkan_present_install(PFN_vkGetInstanceProcAddr next_instance, PFN_vkGetDeviceProcAddr next_device,
                                      ReadyVulkanPresentFunctions *functions)
{
    if (!next_instance || !next_device || !functions) return VK_ERROR_INITIALIZATION_FAILED;
    pthread_mutex_lock(&lock);
    next.next_instance = next_instance;
    next.next_device = next_device;
    pthread_mutex_unlock(&lock);
    *functions = (ReadyVulkanPresentFunctions){get_instance_proc_addr, get_device_proc_addr};
    return VK_SUCCESS;
}

void ready_vulkan_present_statistics(ReadyVulkanPresentStatistics *statistics)
{
    statistics->presented = atomic_load(&stat_presented);
    statistics->copy_ns = atomic_load(&stat_copy_ns);
    statistics->display_ns = atomic_load(&stat_display_ns);
    statistics->last_pixel = atomic_load(&stat_last_pixel);
    statistics->pyrowave_frames = atomic_load(&stat_pyrowave_frames);
    statistics->pyrowave_bytes = atomic_load(&stat_pyrowave_bytes);
}
