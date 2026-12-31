/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Vulkan Video in a process that does not own the card. Started by the card's
 * owner like cuda_probe.c:
 *
 *   ReadyGPUOwner --program LOADER OWNER_BACKEND /abs/video-probe CLIENT_BACKEND LOADER OUTDIR
 *
 * It takes the driver from the client backend (ready_direct_vulkan_acquire_backend_v1)
 * and opens it through the Khronos loader in exclusive direct-driver mode, as
 * Ready does. Offline, the same program runs against a driver library given by
 * path (the mock in video_mock_icd.c):
 *
 *   video-probe --icd DRIVER.dylib LOADER OUTDIR
 *
 * What it does, every step on one line of standard output:
 *   1. Queue families, video extensions, capabilities and formats of H.264, H.265,
 *      AV1 (decode, encode) and VP9 (decode): VIDEO_QUEUE, VIDEO_EXTENSIONS,
 *      VIDEO_CAPS, VIDEO_FORMATS.
 *   2. H.264 decode of a stream whose pictures are known to the byte (I_PCM and
 *      P_Skip macroblocks, h264_pcm.c): VIDEO_DECODE ... mismatched_bytes=0 result=pass.
 *   3. H.264 encode, IDR then P frames, constant QP, feedback queries; SPS and PPS
 *      from vkGetEncodedVideoSessionParametersKHR; OUTDIR/h264_encode.h264 and the
 *      source pictures; then the GPU decodes that stream again and the PSNR
 *      against the source is printed (VIDEO_ENCODE, VIDEO_DECODE_BACK). The driver
 *      script checks the file with ffmpeg afterwards.
 * Every VkResult is printed (VIDEO_VK). Fences wait 5 s at most; a timeout ends
 * the process at once (the owner retires what a client leaves). Exit status 0
 * only when every supported test passed, 2 when no test was supported.
 *
 * The decode test runs once for each output mode the driver offers: the DPB
 * picture is the output (coincide, read back from the DPB layers) or a separate
 * image (distinct). DPB slot i is always array layer i of one image, which is
 * what RADV needs on UVD (it hands the firmware the whole image). The active
 * slots mirror the H.264 DPB (max_num_ref_frames + 1 slots, retired slots
 * reused, the whole reference set passed), and each picture is read back as
 * soon as it is decoded; the verdict covers the pictures that came back.
 *
 * Environment: VIDEO_PROBE_DPB=coincide|distinct runs one output mode only,
 * VIDEO_PROBE_QP (default 24), VIDEO_PROBE_SKIP_ENCODE=1, VIDEO_PROBE_FAULT=reference
 * (one P frame decoded against the wrong reference: the comparison must fail) or
 * fresh_slots (a new DPB slot per picture, never reused, as the first version did:
 * a driver may refuse it after the second IDR). */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "ReadyDirectVulkanLibraryProbe.h"
#include "h264_pcm.h"
#include "video_std.h"
#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TIMEOUT_NS 5000000000ull
#define NONE UINT32_MAX
enum { ENCODE_FRAMES = 8, ENCODE_WIDTH = 256, ENCODE_HEIGHT = 128, MAX_FRAMES = 16, MAX_SLICES = H264_MAX_SLICES };

#define INSTANCE_FUNCS(X) X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) \
    X(GetPhysicalDeviceQueueFamilyProperties2) X(GetPhysicalDeviceMemoryProperties) X(EnumerateDeviceExtensionProperties) \
    X(GetPhysicalDeviceFeatures2) X(GetPhysicalDeviceVideoCapabilitiesKHR) X(GetPhysicalDeviceVideoFormatPropertiesKHR) \
    X(CreateDevice) X(GetDeviceProcAddr)
#define DEVICE_FUNCS(X) X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) X(CreateBuffer) X(DestroyBuffer) \
    X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) X(MapMemory) \
    X(InvalidateMappedMemoryRanges) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory) \
    X(CreateImageView) X(DestroyImageView) X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(ResetCommandBuffer) X(CreateFence) X(DestroyFence) X(WaitForFences) \
    X(ResetFences) X(CreateSemaphore) X(DestroySemaphore) X(QueueSubmit2) X(CreateQueryPool) X(DestroyQueryPool) \
    X(GetQueryPoolResults) X(CmdResetQueryPool) X(CmdBeginQuery) X(CmdEndQuery) X(CmdPipelineBarrier2) \
    X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) X(CreateVideoSessionKHR) X(DestroyVideoSessionKHR) \
    X(GetVideoSessionMemoryRequirementsKHR) X(BindVideoSessionMemoryKHR) X(CreateVideoSessionParametersKHR) \
    X(DestroyVideoSessionParametersKHR) X(CmdBeginVideoCodingKHR) X(CmdEndVideoCodingKHR) X(CmdControlVideoCodingKHR) \
    X(CmdDecodeVideoKHR)
#define ENCODE_FUNCS(X) X(CmdEncodeVideoKHR) X(GetEncodedVideoSessionParametersKHR)

static struct {
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
    PFN_vkCreateInstance CreateInstance;
    PFN_vkEnumerateInstanceVersion EnumerateInstanceVersion;
#define FIELD(name) PFN_vk##name name;
    INSTANCE_FUNCS(FIELD) DEVICE_FUNCS(FIELD) ENCODE_FUNCS(FIELD)
#undef FIELD
} vk;

static const char *ctx = "setup";

static const char *result_name(VkResult r)
{
    switch (r) {
    case VK_SUCCESS: return "SUCCESS";
    case VK_NOT_READY: return "NOT_READY";
    case VK_TIMEOUT: return "TIMEOUT";
    case VK_INCOMPLETE: return "INCOMPLETE";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST: return "DEVICE_LOST";
    case VK_ERROR_EXTENSION_NOT_PRESENT: return "EXTENSION_NOT_PRESENT";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "FEATURE_NOT_PRESENT";
    case VK_ERROR_INCOMPATIBLE_DRIVER: return "INCOMPATIBLE_DRIVER";
    case VK_ERROR_FORMAT_NOT_SUPPORTED: return "FORMAT_NOT_SUPPORTED";
    case VK_ERROR_IMAGE_USAGE_NOT_SUPPORTED_KHR: return "IMAGE_USAGE_NOT_SUPPORTED";
    case VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR: return "VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED";
    case VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR: return "VIDEO_PROFILE_OPERATION_NOT_SUPPORTED";
    case VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR: return "VIDEO_PROFILE_FORMAT_NOT_SUPPORTED";
    case VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR: return "VIDEO_PROFILE_CODEC_NOT_SUPPORTED";
    case VK_ERROR_VIDEO_STD_VERSION_NOT_SUPPORTED_KHR: return "VIDEO_STD_VERSION_NOT_SUPPORTED";
    case VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR: return "INVALID_VIDEO_STD_PARAMETERS";
    default: return "OTHER";
    }
}

static VkResult vk_result(const char *call, VkResult r, int line)
{
    printf("VIDEO_VK ctx=%s call=%s result=%d(%s) line=%d\n", ctx, call, r, result_name(r), line);
    return r;
}
#define VKR(name, ...) vk_result("vk" #name, vk.name(__VA_ARGS__), __LINE__)
#define TRY(name, ...) do { if (VKR(name, __VA_ARGS__) != VK_SUCCESS) goto done; } while (0)
#define NEED(cond, why) do { if (!(cond)) { printf("VIDEO_FAIL ctx=%s reason=%s line=%d\n", ctx, why, __LINE__); goto done; } } while (0)

/* ---- the device ------------------------------------------------------------ */

static VkInstance instance;
static VkPhysicalDevice gpu;
static VkDevice device;
static VkPhysicalDeviceProperties props;
static VkPhysicalDeviceMemoryProperties memory_props;
enum { MAX_FAMILIES = 16 };
static uint32_t family_count;
static VkQueueFamilyProperties2 families[MAX_FAMILIES];
static VkQueueFamilyVideoPropertiesKHR family_video[MAX_FAMILIES];
static VkQueueFamilyQueryResultStatusPropertiesKHR family_status[MAX_FAMILIES];
static uint32_t transfer_family = NONE, decode_family = NONE, encode_family = NONE;
static VkQueue transfer_queue, decode_queue, encode_queue;
static VkCommandPool transfer_pool, decode_pool, encode_pool;
static VkCommandBuffer transfer_cmd, decode_cmd, encode_cmd;
static VkFence fence;
static const char *outdir;

enum { EXT_QUEUE, EXT_DECODE, EXT_DECODE_H264, EXT_DECODE_H265, EXT_DECODE_AV1, EXT_DECODE_VP9, EXT_ENCODE,
       EXT_ENCODE_H264, EXT_ENCODE_H265, EXT_ENCODE_AV1, EXT_COUNT };
static const char *const extension_names[EXT_COUNT] = {
    VK_KHR_VIDEO_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
    VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME,
    VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME,
    VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME};
static bool has_extension[EXT_COUNT];

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags need, VkMemoryPropertyFlags prefer)
{
    uint32_t found = NONE;
    for (uint32_t t = 0; t < memory_props.memoryTypeCount; ++t) {
        const VkMemoryPropertyFlags has = memory_props.memoryTypes[t].propertyFlags;
        if (!(bits >> t & 1) || (has & need) != need) continue;
        if ((has & prefer) == prefer) return t;
        if (found == NONE) found = t;
    }
    return found;
}

static VkResult wait_fence(const char *what)
{
    const VkResult r = VKR(WaitForFences, device, 1, &fence, VK_TRUE, TIMEOUT_NS);
    if (r == VK_TIMEOUT) {
        /* The work may still run: nothing it uses may be freed. The owner retires it with this process. */
        printf("VIDEO_TIMEOUT ctx=%s what=%s seconds=5\n", ctx, what);
        fflush(NULL);
        _exit(4);
    }
    if (r == VK_SUCCESS) (void)VKR(ResetFences, device, 1, &fence);
    return r;
}

static VkResult submit(VkQueue queue, VkCommandBuffer command, VkSemaphore wait, VkSemaphore signal, const char *what)
{
    const VkSemaphoreSubmitInfo waits = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = wait,
                                         .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    const VkSemaphoreSubmitInfo signals = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = signal,
                                           .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    const VkCommandBufferSubmitInfo commands = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = command};
    const VkSubmitInfo2 info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = wait != VK_NULL_HANDLE,
                                .pWaitSemaphoreInfos = &waits, .commandBufferInfoCount = 1, .pCommandBufferInfos = &commands,
                                .signalSemaphoreInfoCount = signal != VK_NULL_HANDLE, .pSignalSemaphoreInfos = &signals};
    const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    VkResult r = VKR(QueueSubmit2, queue, 1, &info, fence);
    if (r == VK_SUCCESS) r = wait_fence(what);
    printf("VIDEO_SUBMIT ctx=%s what=%s result=%d us=%llu\n", ctx, what, r,
           (unsigned long long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1000));
    return r;
}

static void memory_barrier(VkCommandBuffer command, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src,
                           VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst)
{
    const VkMemoryBarrier2 barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = src_stage,
                                      .srcAccessMask = src, .dstStageMask = dst_stage, .dstAccessMask = dst};
    const VkDependencyInfo info = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &barrier};
    vk.CmdPipelineBarrier2(command, &info);
}

static void layer_barrier(VkCommandBuffer command, VkImage image, uint32_t base, uint32_t layers, VkImageLayout from,
                          VkImageLayout to, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src, VkPipelineStageFlags2 dst_stage,
                          VkAccessFlags2 dst)
{
    const VkImageMemoryBarrier2 barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = src_stage,
        .srcAccessMask = src, .dstStageMask = dst_stage, .dstAccessMask = dst, .oldLayout = from, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, base, layers}};
    const VkDependencyInfo info = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                                   .pImageMemoryBarriers = &barrier};
    vk.CmdPipelineBarrier2(command, &info);
}

static void image_barrier(VkCommandBuffer command, VkImage image, uint32_t layers, VkImageLayout from, VkImageLayout to,
                          VkPipelineStageFlags2 src_stage, VkAccessFlags2 src, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst)
{
    layer_barrier(command, image, 0, layers, from, to, src_stage, src, dst_stage, dst);
}

typedef struct {
    VkBuffer buffer;
    VkDeviceMemory memory;
    uint8_t *map;
    VkDeviceSize size;
    bool coherent;
} Buffer;

static VkResult buffer_create(Buffer *b, VkDeviceSize size, VkBufferUsageFlags usage, const void *next, bool host)
{
    *b = (Buffer){.size = size};
    const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = next, .size = size,
                                     .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkResult r = VKR(CreateBuffer, device, &info, NULL, &b->buffer);
    if (r) return r;
    VkMemoryRequirements need;
    vk.GetBufferMemoryRequirements(device, b->buffer, &need);
    uint32_t type = host ? memory_type(need.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
                         : memory_type(need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (host && type == NONE) type = memory_type(need.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0);
    if (type == NONE) { printf("VIDEO_FAIL ctx=%s reason=no_memory_type bits=0x%x host=%d\n", ctx, need.memoryTypeBits, host); return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
    b->coherent = memory_props.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size,
                                           .memoryTypeIndex = type};
    if ((r = VKR(AllocateMemory, device, &allocate, NULL, &b->memory))) return r;
    if ((r = VKR(BindBufferMemory, device, b->buffer, b->memory, 0))) return r;
    if (host) r = VKR(MapMemory, device, b->memory, 0, VK_WHOLE_SIZE, 0, (void **)&b->map);
    return r;
}

static void buffer_read(Buffer *b)
{
    if (b->coherent || !b->map) return;
    const VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = b->memory, .size = VK_WHOLE_SIZE};
    (void)VKR(InvalidateMappedMemoryRanges, device, 1, &range);
}

static void buffer_destroy(Buffer *b)
{
    if (b->buffer) vk.DestroyBuffer(device, b->buffer, NULL);
    if (b->memory) vk.FreeMemory(device, b->memory, NULL);
    *b = (Buffer){0};
}

typedef struct {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    uint32_t layers;
} Image;

static VkResult image_create(Image *im, const VkVideoFormatPropertiesKHR *format, VkExtent2D extent, uint32_t layers,
                             VkImageUsageFlags usage, VkImageUsageFlags view_usage, const VkVideoProfileListInfoKHR *profiles,
                             const uint32_t *queue_families, uint32_t queue_family_count)
{
    *im = (Image){.layers = layers};
    const bool shared = queue_family_count > 1;
    const VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = profiles,
        .imageType = format->imageType, .format = format->format, .extent = {extent.width, extent.height, 1},
        .mipLevels = 1, .arrayLayers = layers, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = format->imageTiling,
        .usage = usage, .sharingMode = shared ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = shared ? queue_family_count : 0, .pQueueFamilyIndices = shared ? queue_families : NULL,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkResult r = VKR(CreateImage, device, &info, NULL, &im->image);
    if (r) return r;
    VkMemoryRequirements need;
    vk.GetImageMemoryRequirements(device, im->image, &need);
    const uint32_t type = memory_type(need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (type == NONE) { printf("VIDEO_FAIL ctx=%s reason=no_image_memory bits=0x%x\n", ctx, need.memoryTypeBits); return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
    const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size,
                                           .memoryTypeIndex = type};
    if ((r = VKR(AllocateMemory, device, &allocate, NULL, &im->memory))) return r;
    if ((r = VKR(BindImageMemory, device, im->image, im->memory, 0))) return r;
    const VkImageViewUsageCreateInfo restricted = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = view_usage};
    const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = &restricted,
        .image = im->image, .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY, .format = format->format,
        .components = format->componentMapping, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers}};
    return VKR(CreateImageView, device, &view, NULL, &im->view);
}

static void image_destroy(Image *im)
{
    if (im->view) vk.DestroyImageView(device, im->view, NULL);
    if (im->image) vk.DestroyImage(device, im->image, NULL);
    if (im->memory) vk.FreeMemory(device, im->memory, NULL);
    *im = (Image){0};
}

/* NV12 layers <-> a tightly packed buffer: luma, then interleaved chroma. */
static void copy_regions(VkBufferImageCopy *regions, uint32_t layers, VkExtent2D extent)
{
    const VkDeviceSize frame = (VkDeviceSize)extent.width * extent.height * 3 / 2;
    for (uint32_t i = 0; i < layers; ++i) {
        regions[2 * i] = (VkBufferImageCopy){.bufferOffset = frame * i,
            .imageSubresource = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, i, 1}, .imageExtent = {extent.width, extent.height, 1}};
        regions[2 * i + 1] = (VkBufferImageCopy){.bufferOffset = frame * i + (VkDeviceSize)extent.width * extent.height,
            .imageSubresource = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, i, 1}, .imageExtent = {extent.width / 2, extent.height / 2, 1}};
    }
}

/* One layer to the buffer at offset: luma, then interleaved chroma. */
static void copy_layer(VkBufferImageCopy *regions, uint32_t layer, VkDeviceSize offset, VkExtent2D extent)
{
    regions[0] = (VkBufferImageCopy){.bufferOffset = offset, .imageSubresource = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, layer, 1},
                                     .imageExtent = {extent.width, extent.height, 1}};
    regions[1] = (VkBufferImageCopy){.bufferOffset = offset + (VkDeviceSize)extent.width * extent.height,
                                     .imageSubresource = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, layer, 1},
                                     .imageExtent = {extent.width / 2, extent.height / 2, 1}};
}

static bool write_file(const char *name, const void *data, size_t size)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", outdir, name);
    FILE *f = fopen(path, "wb");
    const bool ok = f && fwrite(data, 1, size, f) == size;
    if (f && fclose(f)) return false;
    printf("VIDEO_FILE name=%s bytes=%zu ok=%d\n", name, size, ok);
    return ok;
}

/* ---- profiles and capabilities ---------------------------------------------- */

typedef struct {
    VkVideoProfileInfoKHR info;
    union {
        VkBaseInStructure base;
        VkVideoDecodeH264ProfileInfoKHR dh264;
        VkVideoDecodeH265ProfileInfoKHR dh265;
        VkVideoDecodeAV1ProfileInfoKHR dav1;
        VkVideoDecodeVP9ProfileInfoKHR dvp9;
        VkVideoEncodeH264ProfileInfoKHR eh264;
        VkVideoEncodeH265ProfileInfoKHR eh265;
        VkVideoEncodeAV1ProfileInfoKHR eav1;
    } codec;
    VkVideoProfileListInfoKHR list;
} Profile;

typedef struct {
    VkVideoCapabilitiesKHR caps;
    VkVideoDecodeCapabilitiesKHR decode;
    VkVideoEncodeCapabilitiesKHR encode;
    union {
        VkBaseOutStructure base;
        VkVideoDecodeH264CapabilitiesKHR dh264;
        VkVideoDecodeH265CapabilitiesKHR dh265;
        VkVideoDecodeAV1CapabilitiesKHR dav1;
        VkVideoDecodeVP9CapabilitiesKHR dvp9;
        VkVideoEncodeH264CapabilitiesKHR eh264;
        VkVideoEncodeH265CapabilitiesKHR eh265;
        VkVideoEncodeAV1CapabilitiesKHR eav1;
    } codec;
} Caps;

typedef struct {
    const char *codec, *op;
    VkVideoCodecOperationFlagBitsKHR bit;
    unsigned extension;
    bool encode;
} CodecOp;

static const CodecOp codec_ops[] = {
    {"h264", "decode", VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, EXT_DECODE_H264, false},
    {"h265", "decode", VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, EXT_DECODE_H265, false},
    {"av1", "decode", VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, EXT_DECODE_AV1, false},
    {"vp9", "decode", VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, EXT_DECODE_VP9, false},
    {"h264", "encode", VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, EXT_ENCODE_H264, true},
    {"h265", "encode", VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, EXT_ENCODE_H265, true},
    {"av1", "encode", VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR, EXT_ENCODE_AV1, true},
};

static void profile_init(Profile *p, VkVideoCodecOperationFlagBitsKHR op, uint32_t std_profile)
{
    memset(p, 0, sizeof(*p));
    p->info = (VkVideoProfileInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, .pNext = &p->codec,
        .videoCodecOperation = op, .chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
        .lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, .chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR};
    switch (op) {
    case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
        p->codec.dh264 = (VkVideoDecodeH264ProfileInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR,
            .stdProfileIdc = (StdVideoH264ProfileIdc)std_profile, .pictureLayout = VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR};
        break;
    case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
        p->codec.dh265 = (VkVideoDecodeH265ProfileInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR,
            .stdProfileIdc = STD_VIDEO_H265_PROFILE_IDC_MAIN};
        break;
    case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
        p->codec.dav1 = (VkVideoDecodeAV1ProfileInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR,
            .stdProfile = STD_VIDEO_AV1_PROFILE_MAIN};
        break;
    case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
        p->codec.dvp9 = (VkVideoDecodeVP9ProfileInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR,
            .stdProfile = STD_VIDEO_VP9_PROFILE_0};
        break;
    case VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR:
        p->codec.eh264 = (VkVideoEncodeH264ProfileInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR,
            .stdProfileIdc = (StdVideoH264ProfileIdc)std_profile};
        break;
    case VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR:
        p->codec.eh265 = (VkVideoEncodeH265ProfileInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR,
            .stdProfileIdc = STD_VIDEO_H265_PROFILE_IDC_MAIN};
        break;
    case VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR:
        p->codec.eav1 = (VkVideoEncodeAV1ProfileInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PROFILE_INFO_KHR,
            .stdProfile = STD_VIDEO_AV1_PROFILE_MAIN};
        break;
    default:
        break;
    }
    p->list = (VkVideoProfileListInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, .profileCount = 1,
                                          .pProfiles = &p->info};
}

static VkResult caps_query(const Profile *p, Caps *c)
{
    memset(c, 0, sizeof(*c));
    static const struct { VkVideoCodecOperationFlagBitsKHR op; VkStructureType type; } types[] = {
        {VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR},
        {VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR},
        {VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR},
        {VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR},
        {VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR},
        {VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR, VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR},
        {VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR, VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR},
    };
    const bool encode = p->info.videoCodecOperation & (VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR |
                        VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR | VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR);
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); ++i)
        if (types[i].op == p->info.videoCodecOperation) c->codec.base.sType = types[i].type;
    c->caps.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR;
    c->decode.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR;
    c->encode.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR;
    c->caps.pNext = encode ? (void *)&c->encode : (void *)&c->decode;
    c->decode.pNext = c->encode.pNext = &c->codec;
    return VKR(GetPhysicalDeviceVideoCapabilitiesKHR, gpu, &p->info, &c->caps);
}

/* Formats for an image usage, NV12 first. */
static VkResult formats_query(const Profile *p, VkImageUsageFlags usage, VkVideoFormatPropertiesKHR *out, uint32_t *count)
{
    const VkPhysicalDeviceVideoFormatInfoKHR info = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR,
                                                     .pNext = &p->list, .imageUsage = usage};
    const uint32_t room = *count;
    *count = 0;
    VkResult r = VKR(GetPhysicalDeviceVideoFormatPropertiesKHR, gpu, &info, count, NULL);
    if (r) return r;
    if (*count > room) *count = room;
    for (uint32_t i = 0; i < *count; ++i) out[i] = (VkVideoFormatPropertiesKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR};
    r = VKR(GetPhysicalDeviceVideoFormatPropertiesKHR, gpu, &info, count, out);
    if (r == VK_INCOMPLETE) r = VK_SUCCESS;
    /* NV12 with optimal tiling first, then NV12 linear; a DRM modifier tiling would need more structures. */
    int best = -1, rank = 0;
    for (uint32_t i = 0; i < *count; ++i) {
        const int here = out[i].format != VK_FORMAT_G8_B8R8_2PLANE_420_UNORM ? 0 :
                         out[i].imageTiling == VK_IMAGE_TILING_OPTIMAL ? 2 : out[i].imageTiling == VK_IMAGE_TILING_LINEAR ? 1 : 0;
        if (here > rank) { rank = here; best = (int)i; }
    }
    if (best > 0) {
        const VkVideoFormatPropertiesKHR first = out[0];
        out[0] = out[best];
        out[best] = first;
    }
    if (!r && *count && !rank) out[0].format = VK_FORMAT_UNDEFINED; /* nothing usable */
    return r;
}

static void print_formats(const CodecOp *op, const Profile *p, const char *name, VkImageUsageFlags usage)
{
    VkVideoFormatPropertiesKHR formats[16];
    uint32_t count = 16;
    const VkResult r = formats_query(p, usage, formats, &count);
    printf("VIDEO_FORMATS codec=%s op=%s usage=%s result=%d count=%u", op->codec, op->op, name, r, r ? 0 : count);
    for (uint32_t i = 0; !r && i < count; ++i)
        printf(" format%u=%d/%s/flags=0x%x/usage=0x%x", i, formats[i].format,
               formats[i].imageTiling == VK_IMAGE_TILING_OPTIMAL ? "optimal" : formats[i].imageTiling == VK_IMAGE_TILING_LINEAR ? "linear" : "other",
               formats[i].imageCreateFlags, formats[i].imageUsageFlags);
    printf("\n");
}

static bool family_supports(VkVideoCodecOperationFlagBitsKHR bit)
{
    for (uint32_t i = 0; i < family_count; ++i)
        if (family_video[i].videoCodecOperations & bit) return true;
    return false;
}

static void report_caps(void)
{
    for (size_t n = 0; n < sizeof(codec_ops) / sizeof(codec_ops[0]); ++n) {
        const CodecOp *op = &codec_ops[n];
        ctx = "caps";
        if (!has_extension[op->extension] || !has_extension[EXT_QUEUE] || !has_extension[op->encode ? EXT_ENCODE : EXT_DECODE]) {
            printf("VIDEO_CAPS codec=%s op=%s supported=0 reason=no_extension\n", op->codec, op->op);
            continue;
        }
        if (!family_supports(op->bit)) {
            printf("VIDEO_CAPS codec=%s op=%s supported=0 reason=no_queue_family\n", op->codec, op->op);
            continue;
        }
        Profile p;
        Caps c;
        const uint32_t std_profile = !strcmp(op->codec, "h264") ? STD_VIDEO_H264_PROFILE_IDC_MAIN : 0;
        profile_init(&p, op->bit, std_profile);
        const VkResult r = caps_query(&p, &c);
        const VkVideoCapabilitiesKHR *k = &c.caps;
        printf("VIDEO_CAPS codec=%s op=%s profile=%s supported=%d result=%d", op->codec, op->op,
               !strcmp(op->codec, "h264") ? "main" : !strcmp(op->codec, "vp9") ? "0" : "main", r == VK_SUCCESS, r);
        if (r) { printf("\n"); continue; }
        printf(" flags=0x%x min=%ux%u max=%ux%u granularity=%ux%u dpb=%u refs=%u offset_align=%llu size_align=%llu std=%s:%u.%u.%u",
               k->flags, k->minCodedExtent.width, k->minCodedExtent.height, k->maxCodedExtent.width, k->maxCodedExtent.height,
               k->pictureAccessGranularity.width, k->pictureAccessGranularity.height, k->maxDpbSlots, k->maxActiveReferencePictures,
               (unsigned long long)k->minBitstreamBufferOffsetAlignment, (unsigned long long)k->minBitstreamBufferSizeAlignment,
               k->stdHeaderVersion.extensionName, VK_API_VERSION_MAJOR(k->stdHeaderVersion.specVersion),
               VK_API_VERSION_MINOR(k->stdHeaderVersion.specVersion), VK_API_VERSION_PATCH(k->stdHeaderVersion.specVersion));
        if (!op->encode) {
            printf(" decode_flags=0x%x coincide=%d distinct=%d", c.decode.flags,
                   !!(c.decode.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR),
                   !!(c.decode.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR));
        } else {
            printf(" encode_flags=0x%x rc_modes=0x%x rc_layers=%u max_bitrate=%llu quality_levels=%u input_granularity=%ux%u feedback=0x%x",
                   c.encode.flags, c.encode.rateControlModes, c.encode.maxRateControlLayers,
                   (unsigned long long)c.encode.maxBitrate, c.encode.maxQualityLevels, c.encode.encodeInputPictureGranularity.width,
                   c.encode.encodeInputPictureGranularity.height, c.encode.supportedEncodeFeedbackFlags);
        }
        switch (op->bit) {
        case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
            printf(" level=%u field_offset_granularity=%d,%d", video_level_number(c.codec.dh264.maxLevelIdc),
                   c.codec.dh264.fieldOffsetGranularity.x, c.codec.dh264.fieldOffsetGranularity.y);
            break;
        case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR: printf(" level_idc=%d", c.codec.dh265.maxLevelIdc); break;
        case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR: printf(" level=%d", c.codec.dav1.maxLevel); break;
        case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR: printf(" level=%d", c.codec.dvp9.maxLevel); break;
        case VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR:
            printf(" h264_flags=0x%x level=%u max_slices=%u p_refs=%u b_refs=%u l1_refs=%u temporal_layers=%u qp=%d..%d std_syntax=0x%x",
                   c.codec.eh264.flags, video_level_number(c.codec.eh264.maxLevelIdc), c.codec.eh264.maxSliceCount,
                   c.codec.eh264.maxPPictureL0ReferenceCount, c.codec.eh264.maxBPictureL0ReferenceCount,
                   c.codec.eh264.maxL1ReferenceCount, c.codec.eh264.maxTemporalLayerCount, c.codec.eh264.minQp,
                   c.codec.eh264.maxQp, c.codec.eh264.stdSyntaxFlags);
            break;
        case VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR:
            printf(" h265_flags=0x%x level_idc=%d ctb_sizes=0x%x transform_sizes=0x%x p_refs=%u qp=%d..%d std_syntax=0x%x",
                   c.codec.eh265.flags, c.codec.eh265.maxLevelIdc, c.codec.eh265.ctbSizes, c.codec.eh265.transformBlockSizes,
                   c.codec.eh265.maxPPictureL0ReferenceCount, c.codec.eh265.minQp, c.codec.eh265.maxQp, c.codec.eh265.stdSyntaxFlags);
            break;
        case VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR:
            printf(" av1_flags=0x%x level=%d superblocks=0x%x single_refs=%u qindex=%u..%u std_syntax=0x%x", c.codec.eav1.flags,
                   c.codec.eav1.maxLevel, c.codec.eav1.superblockSizes, c.codec.eav1.maxSingleReferenceCount,
                   c.codec.eav1.minQIndex, c.codec.eav1.maxQIndex, c.codec.eav1.stdSyntaxFlags);
            break;
        default:
            break;
        }
        printf("\n");
        if (!op->encode) {
            print_formats(op, &p, "dst", VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
            print_formats(op, &p, "dpb", VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR);
            print_formats(op, &p, "dst_dpb", VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR |
                                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        } else {
            print_formats(op, &p, "src", VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
            print_formats(op, &p, "dpb", VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR);
        }
    }
}

/* ---- video sessions ----------------------------------------------------------- */

typedef struct {
    VkVideoSessionKHR session;
    VkVideoSessionParametersKHR parameters;
    VkDeviceMemory memory[16];
    uint32_t memory_count;
} Session;

static VkResult session_create(Session *s, const Profile *p, uint32_t family, VkFormat picture, VkFormat reference,
                               VkExtent2D extent, uint32_t slots, uint32_t references, const VkExtensionProperties *std)
{
    *s = (Session){0};
    const VkVideoSessionCreateInfoKHR info = {.sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
        .queueFamilyIndex = family, .pVideoProfile = &p->info, .pictureFormat = picture, .maxCodedExtent = extent,
        .referencePictureFormat = reference, .maxDpbSlots = slots, .maxActiveReferencePictures = references,
        .pStdHeaderVersion = std};
    VkResult r = VKR(CreateVideoSessionKHR, device, &info, NULL, &s->session);
    if (r) return r;
    uint32_t count = 0;
    if ((r = VKR(GetVideoSessionMemoryRequirementsKHR, device, s->session, &count, NULL))) return r;
    VkVideoSessionMemoryRequirementsKHR need[16];
    if (count > 16) return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; i < count; ++i) need[i] = (VkVideoSessionMemoryRequirementsKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR};
    if ((r = VKR(GetVideoSessionMemoryRequirementsKHR, device, s->session, &count, need))) return r;
    VkBindVideoSessionMemoryInfoKHR binds[16];
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t type = memory_type(need[i].memoryRequirements.memoryTypeBits, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        printf("VIDEO_SESSION_MEMORY ctx=%s index=%u bind=%u bytes=%llu bits=0x%x type=%d\n", ctx, i, need[i].memoryBindIndex,
               (unsigned long long)need[i].memoryRequirements.size, need[i].memoryRequirements.memoryTypeBits, (int)type);
        if (type == NONE) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = need[i].memoryRequirements.size, .memoryTypeIndex = type};
        if ((r = VKR(AllocateMemory, device, &allocate, NULL, &s->memory[i]))) return r;
        s->memory_count = i + 1;
        binds[i] = (VkBindVideoSessionMemoryInfoKHR){.sType = VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR,
            .memoryBindIndex = need[i].memoryBindIndex, .memory = s->memory[i], .memorySize = need[i].memoryRequirements.size};
    }
    return count ? VKR(BindVideoSessionMemoryKHR, device, s->session, count, binds) : VK_SUCCESS;
}

static void session_destroy(Session *s)
{
    if (s->parameters) vk.DestroyVideoSessionParametersKHR(device, s->parameters, NULL);
    if (s->session) vk.DestroyVideoSessionKHR(device, s->session, NULL);
    for (uint32_t i = 0; i < s->memory_count; ++i) vk.FreeMemory(device, s->memory[i], NULL);
    *s = (Session){0};
}

static VkDeviceSize align_up(VkDeviceSize value, VkDeviceSize alignment)
{
    return alignment > 1 ? (value + alignment - 1) / alignment * alignment : value;
}

/* ---- H.264 decode --------------------------------------------------------------- */

typedef struct {
    const uint8_t *slice[MAX_SLICES]; /* Annex B: start code, then the NAL unit */
    size_t slice_size[MAX_SLICES];
    unsigned slices;
    StdVideoDecodeH264PictureInfo std;
    int reference; /* frame index, or -1 */
} DecodeFrame;



/* Decodes frames in order and reads each picture back to out (NV12) as soon as
 * it is decoded. The session's DPB slots mirror the H.264 DPB, as FFmpeg's
 * Vulkan decoder keeps them: max_num_ref_frames + 1 slots, slot i is array layer
 * i of one image (RADV on UVD addresses references by slot index in that image),
 * a new picture takes the lowest slot that holds no current reference, so a slot
 * the sliding window or an IDR retired is overwritten, and every decode passes
 * the whole current reference set. A slot left active with a retired picture
 * made NVIDIA 620.85.02 refuse the first P picture after a second IDR
 * (VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR: two active slots with the same
 * frame_num and POC). *completed counts the pictures read back. */
enum { DECODE_OK = 0, DECODE_FAILED = 1, DECODE_NO_MODE = 2 };
static int decode_h264(const char *label, const H264Sps *sps, const H264Pps *pps, const DecodeFrame *frames, unsigned count,
                       uint8_t *out, const char *want, const char **mode, unsigned *completed)
{
    int rc = DECODE_FAILED;
    Session session = {0};
    Image dpb = {0}, output = {0};
    Buffer bitstream = {0}, readback = {0};
    VkQueryPool queries = VK_NULL_HANDLE;
    VkSemaphore decoded = VK_NULL_HANDLE, copied = VK_NULL_HANDLE;
    VkDeviceSize offsets[MAX_FRAMES], ranges[MAX_FRAMES];
    uint32_t slice_offsets[MAX_FRAMES][MAX_SLICES];
    VkVideoPictureResourceInfoKHR dpb_pictures[MAX_FRAMES + 1], out_pictures[MAX_FRAMES];
    StdVideoDecodeH264ReferenceInfo references[MAX_FRAMES];
    VkVideoDecodeH264DpbSlotInfoKHR slot_infos[MAX_FRAMES];
    VkBufferImageCopy regions[2];
    VkVideoFormatPropertiesKHR dst_formats[16], dpb_formats[16];
    StdVideoH264SequenceParameterSet std_sps;
    StdVideoH264PictureParameterSet std_pps;
    ctx = label;
    *mode = "none";
    *completed = 0;
    const VkExtent2D extent = {sps->width_mbs * 16, sps->height_map_units * 16};
    const size_t frame_bytes = (size_t)extent.width * extent.height * 3 / 2;
    /* VIDEO_PROBE_FAULT=fresh_slots: one new slot per picture, never reused (the
     * probe's first version, refused by NVIDIA). */
    const char *fault = getenv("VIDEO_PROBE_FAULT");
    const bool fresh_slots = fault && !strcmp(fault, "fresh_slots");
    const uint32_t max_refs = sps->max_num_ref_frames ? sps->max_num_ref_frames : 1;
    const uint32_t slots = fresh_slots ? count : max_refs + 1;
    Profile p;
    Caps c;
    profile_init(&p, VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, sps->profile_idc);
    NEED(count && count <= MAX_FRAMES && slots <= MAX_FRAMES + 1 && sps->frame_mbs_only && sps->chroma_format_idc == 1 &&
         !sps->bit_depth_luma_minus8 && !sps->bit_depth_chroma_minus8, "stream_shape");
    NEED(decode_family != NONE, "no_decode_queue");
    NEED(caps_query(&p, &c) == VK_SUCCESS, "profile_not_supported");
    const VkVideoCapabilitiesKHR *k = &c.caps;
    NEED(extent.width >= k->minCodedExtent.width && extent.height >= k->minCodedExtent.height &&
         extent.width <= k->maxCodedExtent.width && extent.height <= k->maxCodedExtent.height, "coded_extent");
    NEED(k->maxDpbSlots >= slots && k->maxActiveReferencePictures >= max_refs, "dpb_slots");
    NEED((unsigned)c.codec.dh264.maxLevelIdc >= (unsigned)video_std_level(sps->level_idc), "level");
    const bool coincide_ok = c.decode.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR,
               distinct_ok = c.decode.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR;
    if ((want && !strcmp(want, "coincide") && !coincide_ok) || (want && !strcmp(want, "distinct") && !distinct_ok)) {
        rc = DECODE_NO_MODE;
        goto done;
    }
    uint32_t n = 16;
    bool coincide = false;
    if (coincide_ok && !(want && !strcmp(want, "distinct"))) {
        /* One image is the DPB and the output: each picture is read back from its slot's layer. */
        coincide = formats_query(&p, VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR |
                                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT, dpb_formats, &n) == VK_SUCCESS &&
                   n && dpb_formats[0].format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        if (!coincide) printf("VIDEO_NOTE ctx=%s coincide=unusable formats=%u\n", ctx, n);
    }
    if (!coincide) {
        NEED(distinct_ok && !(want && !strcmp(want, "coincide")), "no_usable_output_mode");
        n = 16;
        NEED(formats_query(&p, VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, dst_formats, &n) ==
             VK_SUCCESS && n && dst_formats[0].format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, "no_nv12_output_format");
        n = 16;
        NEED(formats_query(&p, VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR, dpb_formats, &n) == VK_SUCCESS && n &&
             dpb_formats[0].format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, "no_nv12_dpb_format");
    }
    *mode = coincide ? "coincide" : "distinct";
    const bool status_queries = family_status[decode_family].queryResultStatusSupport;
    printf("VIDEO_DECODE_SETUP ctx=%s mode=%s frames=%u extent=%ux%u profile=%u level=%u max_refs=%u slots=%u dpb_format=%d "
           "output_format=%d tiling=%d status_queries=%d\n", ctx, *mode, count, extent.width, extent.height, sps->profile_idc,
           sps->level_idc, max_refs, slots, dpb_formats[0].format, coincide ? dpb_formats[0].format : dst_formats[0].format,
           dpb_formats[0].imageTiling, status_queries);
    const uint32_t queue_families[2] = {decode_family, transfer_family};
    const uint32_t shared = decode_family == transfer_family ? 1 : 2;
    NEED(session_create(&session, &p, decode_family, coincide ? dpb_formats[0].format : dst_formats[0].format,
                        dpb_formats[0].format, extent, slots, max_refs, &k->stdHeaderVersion) == VK_SUCCESS, "session");
    video_std_sps(sps, &std_sps);
    video_std_pps(pps, &std_pps);
    const VkVideoDecodeH264SessionParametersAddInfoKHR add = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR,
        .stdSPSCount = 1, .pStdSPSs = &std_sps, .stdPPSCount = 1, .pStdPPSs = &std_pps};
    const VkVideoDecodeH264SessionParametersCreateInfoKHR h264_parameters = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .maxStdSPSCount = 1, .maxStdPPSCount = 1, .pParametersAddInfo = &add};
    const VkVideoSessionParametersCreateInfoKHR parameters = {.sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .pNext = &h264_parameters, .videoSession = session.session};
    TRY(CreateVideoSessionParametersKHR, device, &parameters, NULL, &session.parameters);

    /* Each picture's slices in its own aligned range of one buffer, each slice
     * after a three-byte start code 00 00 01 (as FFmpeg's Vulkan decoder passes them). */
    const uint8_t *slice_data[MAX_FRAMES][MAX_SLICES];
    size_t slice_bytes[MAX_FRAMES][MAX_SLICES];
    VkDeviceSize at = 0;
    for (unsigned i = 0; i < count; ++i) {
        NEED(frames[i].slices && frames[i].slices <= MAX_SLICES, "slices");
        offsets[i] = align_up(at, k->minBitstreamBufferOffsetAlignment);
        size_t bytes = 0;
        for (unsigned s = 0; s < frames[i].slices; ++s) {
            const uint8_t *data = frames[i].slice[s];
            size_t size = frames[i].slice_size[s];
            if (size >= 4 && !data[0] && !data[1] && !data[2] && data[3] == 1) { ++data; --size; }
            NEED(size >= 4 && !data[0] && !data[1] && data[2] == 1, "slice_start_code");
            slice_data[i][s] = data;
            slice_bytes[i][s] = size;
            slice_offsets[i][s] = (uint32_t)bytes;
            bytes += size;
        }
        ranges[i] = align_up(bytes, k->minBitstreamBufferSizeAlignment);
        at = offsets[i] + ranges[i];
    }
    NEED(buffer_create(&bitstream, at, VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR, &p.list, true) == VK_SUCCESS, "bitstream_buffer");
    memset(bitstream.map, 0, at);
    for (unsigned i = 0; i < count; ++i)
        for (unsigned s = 0; s < frames[i].slices; ++s)
            memcpy(bitstream.map + offsets[i] + slice_offsets[i][s], slice_data[i][s], slice_bytes[i][s]);
    NEED(image_create(&dpb, &dpb_formats[0], extent, slots,
                      coincide ? VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT : VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR,
                      coincide ? VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR :
                                 VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR,
                      &p.list, queue_families, coincide ? shared : 1) == VK_SUCCESS, "dpb_image");
    if (!coincide)
        NEED(image_create(&output, &dst_formats[0], extent, count, VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR |
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR, &p.list, queue_families,
                          shared) == VK_SUCCESS, "output_image");
    NEED(buffer_create(&readback, frame_bytes * count, VK_BUFFER_USAGE_TRANSFER_DST_BIT, NULL, true) == VK_SUCCESS, "readback_buffer");
    if (status_queries) {
        const VkQueryPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .pNext = &p.info,
                                            .queryType = VK_QUERY_TYPE_RESULT_STATUS_ONLY_KHR, .queryCount = count};
        TRY(CreateQueryPool, device, &info, NULL, &queries);
    }
    TRY(CreateSemaphore, device, &(VkSemaphoreCreateInfo){.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}, NULL, &decoded);
    TRY(CreateSemaphore, device, &(VkSemaphoreCreateInfo){.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}, NULL, &copied);
    for (uint32_t s = 0; s < slots; ++s)
        dpb_pictures[s] = (VkVideoPictureResourceInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
            .codedExtent = extent, .baseArrayLayer = s, .imageViewBinding = dpb.view};
    for (unsigned i = 0; i < count; ++i) {
        out_pictures[i] = (VkVideoPictureResourceInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
            .codedExtent = extent, .baseArrayLayer = i, .imageViewBinding = output.view};
        references[i] = (StdVideoDecodeH264ReferenceInfo){.FrameNum = frames[i].std.frame_num,
            .PicOrderCnt = {frames[i].std.PicOrderCnt[0], frames[i].std.PicOrderCnt[1]}};
        slot_infos[i] = (VkVideoDecodeH264DpbSlotInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR,
                                                          .pStdReferenceInfo = &references[i]};
    }

    /* The H.264 reference set in decoding order: frame index and slot (sliding window, 8.2.5.3). */
    int ref_frame[MAX_FRAMES + 1], ref_slot[MAX_FRAMES + 1];
    unsigned ref_count = 0;
    for (unsigned i = 0; i < count; ++i) {
        const VkCommandBuffer command = decode_cmd;
        if (frames[i].std.flags.IdrPicFlag) ref_count = 0; /* an IDR marks every reference unused */
        /* The lowest slot that holds no current reference. */
        uint32_t setup_slot = 0;
        if (fresh_slots) {
            setup_slot = i;
        } else {
            for (bool taken = true; taken && setup_slot < slots;) {
                taken = false;
                for (unsigned r = 0; r < ref_count; ++r) taken |= ref_slot[r] == (int)setup_slot;
                if (taken) ++setup_slot;
            }
        }
        NEED(setup_slot < slots, "no_free_slot");
        NEED(frames[i].reference < 0 || ref_count, "p_picture_without_reference");
        TRY(ResetCommandBuffer, command, 0);
        TRY(BeginCommandBuffer, command, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                                     .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT});
        if (i == 0) {
            image_barrier(command, dpb.image, slots, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR,
                          VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
                          VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
            if (!coincide)
                image_barrier(command, output.image, count, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR,
                              VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
                              VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
        } else {
            /* Earlier pictures are this one's references. */
            memory_barrier(command, VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR,
                           VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
                           VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
        }
        if (queries) vk.CmdResetQueryPool(command, queries, i, 1);
        VkVideoReferenceSlotInfoKHR bound[MAX_FRAMES + 2];
        uint32_t bound_count = 0;
        for (unsigned r = 0; r < ref_count; ++r)
            bound[bound_count++] = (VkVideoReferenceSlotInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
                .pNext = &slot_infos[ref_frame[r]], .slotIndex = ref_slot[r], .pPictureResource = &dpb_pictures[ref_slot[r]]};
        bound[bound_count++] = (VkVideoReferenceSlotInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
            .slotIndex = -1, .pPictureResource = &dpb_pictures[setup_slot]};
        const VkVideoBeginCodingInfoKHR coding = {.sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR,
            .videoSession = session.session, .videoSessionParameters = session.parameters,
            .referenceSlotCount = bound_count, .pReferenceSlots = bound};
        vk.CmdBeginVideoCodingKHR(command, &coding);
        if (i == 0) {
            const VkVideoCodingControlInfoKHR control = {.sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR,
                                                         .flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR};
            vk.CmdControlVideoCodingKHR(command, &control);
        }
        if (queries) vk.CmdBeginQuery(command, queries, i, 0);
        const VkVideoReferenceSlotInfoKHR setup = {.sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
            .pNext = &slot_infos[i], .slotIndex = (int32_t)setup_slot, .pPictureResource = &dpb_pictures[setup_slot]};
        const VkVideoDecodeH264PictureInfoKHR picture = {.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR,
            .pStdPictureInfo = &frames[i].std, .sliceCount = frames[i].slices, .pSliceOffsets = slice_offsets[i]};
        const VkVideoDecodeInfoKHR decode = {.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, .pNext = &picture,
            .srcBuffer = bitstream.buffer, .srcBufferOffset = offsets[i], .srcBufferRange = ranges[i],
            .dstPictureResource = coincide ? dpb_pictures[setup_slot] : out_pictures[i], .pSetupReferenceSlot = &setup,
            .referenceSlotCount = ref_count, .pReferenceSlots = ref_count ? bound : NULL};
        vk.CmdDecodeVideoKHR(command, &decode);
        if (queries) vk.CmdEndQuery(command, queries, i);
        vk.CmdEndVideoCodingKHR(command, &(VkVideoEndCodingInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR});
        TRY(EndCommandBuffer, command);
        NEED(submit(decode_queue, command, i ? copied : VK_NULL_HANDLE, decoded, "decode") == VK_SUCCESS, "decode_submit");
        int32_t status = INT32_MIN;
        VkResult got = VK_SUCCESS;
        if (queries)
            got = VKR(GetQueryPoolResults, device, queries, i, 1, sizeof(status), &status, sizeof(status),
                      VK_QUERY_RESULT_WITH_STATUS_BIT_KHR);
        printf("VIDEO_DECODE_FRAME ctx=%s index=%u idr=%d frame_num=%u poc=%d references=%u slot=%u slices=%u bytes=%llu status=%d\n",
               ctx, i, frames[i].std.flags.IdrPicFlag, frames[i].std.frame_num, frames[i].std.PicOrderCnt[0], ref_count,
               setup_slot, frames[i].slices, (unsigned long long)ranges[i], queries ? status : 1);
        NEED(got == VK_SUCCESS && (!queries || status == VK_QUERY_RESULT_STATUS_COMPLETE_KHR), "decode_status");

        /* This picture back to the host now: in coincide mode its layer is a slot that will be reused. */
        VkImage image = coincide ? dpb.image : output.image;
        const uint32_t layer = coincide ? setup_slot : i;
        const VkImageLayout layout = coincide ? VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR : VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR;
        TRY(ResetCommandBuffer, transfer_cmd, 0);
        TRY(BeginCommandBuffer, transfer_cmd, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                                          .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT});
        layer_barrier(transfer_cmd, image, layer, 1, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                      0, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        copy_layer(regions, layer, frame_bytes * i, extent);
        vk.CmdCopyImageToBuffer(transfer_cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 2, regions);
        /* Back to the layout the decoder expects; the semaphore orders it before the next decode. */
        layer_barrier(transfer_cmd, image, layer, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout, VK_PIPELINE_STAGE_2_COPY_BIT, 0,
                      VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0);
        memory_barrier(transfer_cmd, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                       VK_ACCESS_2_HOST_READ_BIT);
        TRY(EndCommandBuffer, transfer_cmd);
        NEED(submit(transfer_queue, transfer_cmd, decoded, copied, "readback") == VK_SUCCESS, "readback_submit");
        buffer_read(&readback);
        memcpy(out + frame_bytes * i, readback.map + frame_bytes * i, frame_bytes);
        *completed = i + 1;

        /* Sliding window marking (8.2.5.3); VIDEO_PROBE_FAULT=reference drops picture 1 from it. */
        const bool dropped = fault && !strcmp(fault, "reference") && i == 1;
        if (frames[i].std.flags.is_reference && !dropped) {
            if (ref_count == max_refs) {
                memmove(ref_frame, ref_frame + 1, (ref_count - 1) * sizeof(*ref_frame));
                memmove(ref_slot, ref_slot + 1, (ref_count - 1) * sizeof(*ref_slot));
                --ref_count;
            }
            ref_frame[ref_count] = (int)i;
            ref_slot[ref_count++] = (int)setup_slot;
        }
    }
    rc = DECODE_OK;
done:
    if (rc == DECODE_FAILED && device) (void)VKR(DeviceWaitIdle, device);
    if (decoded) vk.DestroySemaphore(device, decoded, NULL);
    if (copied) vk.DestroySemaphore(device, copied, NULL);
    if (queries) vk.DestroyQueryPool(device, queries, NULL);
    buffer_destroy(&readback);
    buffer_destroy(&bitstream);
    image_destroy(&output);
    image_destroy(&dpb);
    session_destroy(&session);
    return rc;
}

static void decode_picture_info(const H264Sps *sps, const H264Pps *pps, const H264SliceHeader *h, int32_t top, int32_t bottom,
                                StdVideoDecodeH264PictureInfo *out)
{
    *out = (StdVideoDecodeH264PictureInfo){
        .flags = {.is_intra = h264_slice_kind(h) == 2, .IdrPicFlag = h264_slice_is_idr(h), .is_reference = h->ref_idc != 0},
        .seq_parameter_set_id = sps->sps_id, .pic_parameter_set_id = pps->pps_id,
        .frame_num = (uint16_t)h->frame_num, .idr_pic_id = (uint16_t)h->idr_pic_id, .PicOrderCnt = {top, bottom}};
}

/* Mismatching bytes of count NV12 pictures; the first one is described in where. */
static size_t compare_pictures(const uint8_t *expected, const uint8_t *seen, unsigned count, unsigned width, unsigned height,
                               char *where, size_t room, unsigned *frames_wrong)
{
    const size_t frame = (size_t)width * height * 3 / 2;
    size_t wrong = 0;
    *frames_wrong = 0;
    snprintf(where, room, "none");
    for (unsigned k = 0; k < count; ++k) {
        size_t here = 0;
        for (size_t i = 0; i < frame; ++i) {
            if (expected[k * frame + i] == seen[k * frame + i]) continue;
            if (!wrong && !here) {
                const bool luma = i < (size_t)width * height;
                const size_t at = luma ? i : i - (size_t)width * height;
                snprintf(where, room, "frame%u:%s:x%zu:y%zu:expected%u:got%u", k, luma ? "y" : at % 2 ? "cr" : "cb",
                         luma ? at % width : at % width / 2, at / width, expected[k * frame + i], seen[k * frame + i]);
            }
            ++here;
        }
        wrong += here;
        *frames_wrong += here != 0;
    }
    return wrong;
}

/* ---- tests ------------------------------------------------------------------------ */

enum { PASS = 0, FAIL = 1, UNSUPPORTED = -1 };

static int test_decode_pcm(void)
{
    ctx = "decode.h264.pcm";
    if (!has_extension[EXT_DECODE_H264] || decode_family == NONE ||
        !(family_video[decode_family].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR)) {
        printf("VIDEO_DECODE codec=h264 test=pcm result=unsupported\n");
        return UNSUPPORTED;
    }
    H264PcmStream st;
    if (!h264_pcm_stream(&st)) { printf("VIDEO_DECODE codec=h264 test=pcm result=fail reason=generator\n"); return FAIL; }
    DecodeFrame frames[PCM_FRAMES];
    for (unsigned k = 0; k < PCM_FRAMES; ++k) {
        const bool idr = h264_slice_is_idr(&st.frame[k].header);
        frames[k] = (DecodeFrame){.slice = {st.frame[k].nal}, .slice_size = {st.frame[k].size}, .slices = 1,
                                  .reference = idr ? -1 : (int)k - 1};
        decode_picture_info(&st.sps, &st.pps, &st.frame[k].header, st.frame[k].poc, st.frame[k].poc, &frames[k].std);
    }
    uint8_t *seen = calloc(PCM_FRAMES, PCM_FRAME_BYTES);
    const char *forced = getenv("VIDEO_PROBE_DPB");
    const char *const modes[2] = {forced ? forced : "coincide", forced ? NULL : "distinct"};
    int result = PASS;
    unsigned ran = 0;
    for (unsigned m = 0; m < 2 && modes[m] && seen; ++m) {
        const char *mode = "none";
        unsigned completed = 0;
        memset(seen, 0, (size_t)PCM_FRAMES * PCM_FRAME_BYTES);
        const int rc = decode_h264("decode.h264.pcm", &st.sps, &st.pps, frames, PCM_FRAMES, seen, modes[m], &mode, &completed);
        if (rc == DECODE_NO_MODE) {
            printf("VIDEO_DECODE codec=h264 test=pcm mode=%s result=mode_not_offered\n", modes[m]);
            continue;
        }
        ++ran;
        /* The pictures that did come back are compared even when a later one failed. */
        char where[160], name[64];
        unsigned frames_wrong = 0;
        const size_t wrong = compare_pictures(st.expected, seen, completed, PCM_WIDTH, PCM_HEIGHT, where, sizeof(where), &frames_wrong);
        snprintf(name, sizeof(name), "h264_pcm_gpu_decode_%s.nv12", mode);
        if (completed) write_file(name, seen, (size_t)completed * PCM_FRAME_BYTES);
        if (wrong || rc) result = FAIL;
        printf("VIDEO_DECODE codec=h264 test=pcm frames=%d completed=%u width=%d height=%d mode=%s bytes=%u mismatched_bytes=%zu "
               "mismatched_frames=%u first_mismatch=%s result=%s%s\n", PCM_FRAMES, completed, PCM_WIDTH, PCM_HEIGHT, mode,
               completed * PCM_FRAME_BYTES, wrong, frames_wrong, where, wrong || rc ? "fail" : "pass",
               rc ? " reason=gpu" : "");
    }
    if (!ran) {
        printf("VIDEO_DECODE codec=h264 test=pcm result=fail reason=no_output_mode\n");
        result = FAIL;
    }
    free(seen);
    h264_pcm_stream_free(&st);
    return result;
}

/* Parameter sets as the driver wrote them: Annex B or bare NAL units. */
static bool parse_parameter_set(const uint8_t *data, size_t size, unsigned type, H264Sps *sps, H264Pps *pps, const char **why)
{
    H264Nal nals[4];
    size_t count = h264_split(data, size, nals, 4);
    H264Nal bare = {.start = 0, .size = size, .type = size ? data[0] & 31u : 0};
    const H264Nal *found = NULL;
    for (size_t i = 0; i < count; ++i) if (nals[i].type == type) found = &nals[i];
    if (!count && bare.type == type) found = &bare;
    if (!found || found->size < 2) { *why = "parameter set missing"; return false; }
    uint8_t rbsp[512];
    if (found->size - 1 > sizeof(rbsp)) { *why = "parameter set too large"; return false; }
    const size_t n = h264_unescape(rbsp, data + found->start + 1, found->size - 1);
    return type == 7 ? h264_parse_sps(rbsp, n, sps, why) : h264_parse_pps(rbsp, n, pps, why);
}

static void append_annexb(uint8_t *stream, size_t *at, const uint8_t *data, size_t size)
{
    const bool framed = size >= 3 && data[0] == 0 && data[1] == 0 && (data[2] == 1 || (size >= 4 && data[2] == 0 && data[3] == 1));
    if (!framed) { memcpy(stream + *at, "\0\0\0\1", 4); *at += 4; }
    memcpy(stream + *at, data, size);
    *at += size;
}

/* The encoded stream decoded again by the GPU, against the source pictures. */
static int decode_back(const uint8_t *stream, size_t size, const uint8_t *source, unsigned count, double *psnr_min)
{
    ctx = "decode_back.h264";
    const char *why = "ok";
    H264Sps sps;
    H264Pps pps;
    H264Picture pictures[MAX_FRAMES];
    DecodeFrame frames[MAX_FRAMES];
    unsigned count_found = 0, others = 0;
    if (!h264_index(stream, size, &sps, &pps, pictures, MAX_FRAMES, &count_found, &others, &why) || count_found != count) {
        printf("VIDEO_DECODE_BACK codec=h264 result=skipped reason=\"%s\" pictures=%u\n", why, count_found);
        return UNSUPPORTED;
    }
    for (unsigned k = 0; k < count; ++k) {
        const H264Picture *picture = &pictures[k];
        frames[k] = (DecodeFrame){.slices = picture->slices, .reference = picture->reference};
        for (unsigned s = 0; s < picture->slices; ++s) {
            frames[k].slice[s] = stream + picture->slice_offset[s];
            frames[k].slice_size[s] = picture->slice_size[s];
        }
        decode_picture_info(&sps, &pps, &picture->header, picture->poc_top, picture->poc_bottom, &frames[k].std);
    }
    int result = FAIL;
    printf("VIDEO_ENCODE_STREAM codec=h264 profile=%u level=%u poc_type=%u cabac=%d deblocking_control=%d transform_8x8=%d "
           "vui=%d refs=%u other_nal_units=%u\n", sps.profile_idc, sps.level_idc, sps.poc_type, pps.entropy_coding_mode,
           pps.deblocking_filter_control, pps.transform_8x8_mode, sps.vui, sps.max_num_ref_frames, others);
    const unsigned width = sps.width_mbs * 16, height = sps.height_map_units * 16;
    if (width != ENCODE_WIDTH || height != ENCODE_HEIGHT) {
        printf("VIDEO_DECODE_BACK codec=h264 result=fail reason=size width=%u height=%u\n", width, height);
        return FAIL;
    }
    const size_t frame = (size_t)width * height * 3 / 2;
    uint8_t *seen = calloc(count, frame);
    const char *mode = "none";
    unsigned completed = 0;
    if (!seen || decode_h264("decode_back.h264", &sps, &pps, frames, count, seen, getenv("VIDEO_PROBE_DPB"), &mode, &completed)) {
        printf("VIDEO_DECODE_BACK codec=h264 frames=%u completed=%u mode=%s result=fail reason=gpu\n", count, completed, mode);
        free(seen);
        return FAIL;
    }
    write_file("h264_encode_gpu_decode.nv12", seen, frame * count);
    double y_min = 999, all_min = 999, y_sum = 0;
    for (unsigned k = 0; k < count; ++k) {
        const double y = video_psnr(source + k * frame, seen + k * frame, (size_t)width * height);
        const double all = video_psnr(source + k * frame, seen + k * frame, frame);
        printf("VIDEO_DECODE_BACK_FRAME index=%u psnr_y=%.2f psnr=%.2f\n", k, y, all);
        y_min = y < y_min ? y : y_min;
        all_min = all < all_min ? all : all_min;
        y_sum += y;
    }
    *psnr_min = y_min;
    result = y_min >= 30.0 ? PASS : FAIL;
    printf("VIDEO_DECODE_BACK codec=h264 frames=%u mode=%s psnr_y_min=%.2f psnr_y_avg=%.2f psnr_min=%.2f threshold=30 result=%s\n",
           count, mode, y_min, y_sum / count, all_min, result == PASS ? "pass" : "fail");
    free(seen);
    return result;
}

static VkResult encoded_parameters(VkVideoSessionParametersKHR parameters, bool sps, uint8_t *out, size_t *size)
{
    const VkVideoEncodeH264SessionParametersGetInfoKHR h264 = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_GET_INFO_KHR, .writeStdSPS = sps, .writeStdPPS = !sps};
    const VkVideoEncodeSessionParametersGetInfoKHR info = {.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR,
                                                           .pNext = &h264, .videoSessionParameters = parameters};
    VkVideoEncodeH264SessionParametersFeedbackInfoKHR h264_feedback = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_FEEDBACK_INFO_KHR};
    VkVideoEncodeSessionParametersFeedbackInfoKHR feedback = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_FEEDBACK_INFO_KHR, .pNext = &h264_feedback};
    size_t room = *size;
    *size = 0;
    VkResult r = VKR(GetEncodedVideoSessionParametersKHR, device, &info, &feedback, size, NULL);
    if (r == VK_SUCCESS && (*size == 0 || *size > room)) r = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (r == VK_SUCCESS) r = VKR(GetEncodedVideoSessionParametersKHR, device, &info, NULL, size, out);
    printf("VIDEO_ENCODE_PARAMETERS codec=h264 which=%s result=%d bytes=%zu overrides=%d sps_overrides=%d pps_overrides=%d\n",
           sps ? "sps" : "pps", r, *size, feedback.hasOverrides, h264_feedback.hasStdSPSOverrides,
           h264_feedback.hasStdPPSOverrides);
    return r;
}

static int test_encode_h264(void)
{
    ctx = "encode.h264";
    if (!has_extension[EXT_ENCODE_H264] || !has_extension[EXT_ENCODE] || encode_family == NONE || !vk.CmdEncodeVideoKHR ||
        !vk.GetEncodedVideoSessionParametersKHR ||
        !(family_video[encode_family].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR)) {
        printf("VIDEO_ENCODE codec=h264 result=unsupported\n");
        return UNSUPPORTED;
    }
    if (getenv("VIDEO_PROBE_SKIP_ENCODE")) { printf("VIDEO_ENCODE codec=h264 result=unsupported reason=skipped\n"); return UNSUPPORTED; }
    int rc = FAIL;
    Session session = {0};
    Image source = {0}, dpb = {0};
    Buffer staging = {0}, bitstream = {0};
    VkQueryPool feedback = VK_NULL_HANDLE;
    VkSemaphore uploaded = VK_NULL_HANDLE;
    uint8_t *stream = NULL;
    size_t stream_size = 0, total = 0;
    const unsigned count = ENCODE_FRAMES;
    const VkExtent2D extent = {ENCODE_WIDTH, ENCODE_HEIGHT};
    const size_t frame_bytes = (size_t)ENCODE_WIDTH * ENCODE_HEIGHT * 3 / 2;
    VkVideoPictureResourceInfoKHR source_pictures[MAX_FRAMES], dpb_pictures[MAX_FRAMES];
    StdVideoEncodeH264ReferenceInfo references[MAX_FRAMES];
    VkVideoEncodeH264DpbSlotInfoKHR slot_infos[MAX_FRAMES];
    VkBufferImageCopy regions[2 * MAX_FRAMES];
    VkVideoFormatPropertiesKHR src_formats[16], dpb_formats[16];
    StdVideoH264SequenceParameterSet std_sps;
    StdVideoH264PictureParameterSet std_pps;
    uint8_t sps_bytes[512], pps_bytes[512];
    size_t sps_size = sizeof(sps_bytes), pps_size = sizeof(pps_bytes);
    Profile p;
    Caps c;
    static const StdVideoH264ProfileIdc choices[] = {STD_VIDEO_H264_PROFILE_IDC_MAIN, STD_VIDEO_H264_PROFILE_IDC_HIGH,
                                                     STD_VIDEO_H264_PROFILE_IDC_BASELINE};
    StdVideoH264ProfileIdc chosen = STD_VIDEO_H264_PROFILE_IDC_INVALID;
    for (size_t i = 0; i < 3 && chosen == STD_VIDEO_H264_PROFILE_IDC_INVALID; ++i) {
        profile_init(&p, VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR, choices[i]);
        if (caps_query(&p, &c) == VK_SUCCESS) chosen = choices[i];
    }
    NEED(chosen != STD_VIDEO_H264_PROFILE_IDC_INVALID, "no_profile");
    const VkVideoCapabilitiesKHR *k = &c.caps;
    const VkVideoEncodeH264CapabilitiesKHR *h264 = &c.codec.eh264;
    NEED(extent.width >= k->minCodedExtent.width && extent.height >= k->minCodedExtent.height &&
         extent.width <= k->maxCodedExtent.width && extent.height <= k->maxCodedExtent.height, "coded_extent");
    NEED(k->maxDpbSlots >= 2 && k->maxActiveReferencePictures >= 1 && h264->maxPPictureL0ReferenceCount >= 1, "references");
    const bool constant_qp = c.encode.rateControlModes & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
    int qp = getenv("VIDEO_PROBE_QP") ? atoi(getenv("VIDEO_PROBE_QP")) : 24;
    if (qp < h264->minQp) qp = h264->minQp;
    if (qp > h264->maxQp) qp = h264->maxQp;
    const VkVideoEncodeFeedbackFlagsKHR feedback_flags = c.encode.supportedEncodeFeedbackFlags &
        (VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BUFFER_OFFSET_BIT_KHR | VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR);
    NEED(feedback_flags & VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR, "no_bytes_written_feedback");
    uint32_t n = 16;
    NEED(formats_query(&p, VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT, src_formats, &n) ==
         VK_SUCCESS && n && src_formats[0].format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, "no_nv12_source_format");
    n = 16;
    NEED(formats_query(&p, VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR, dpb_formats, &n) == VK_SUCCESS && n &&
         dpb_formats[0].format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, "no_nv12_dpb_format");
    /* Two slots: the reference and the picture being encoded, the oldest overwritten (sliding window of one). */
    const uint32_t slots = 2;
    printf("VIDEO_ENCODE_SETUP codec=h264 profile=%d frames=%u extent=%ux%u slots=%u rate_control=%s qp=%d feedback=0x%x "
           "source_format=%d dpb_format=%d std_syntax=0x%x\n", chosen, count, extent.width, extent.height, slots,
           constant_qp ? "disabled" : "default", constant_qp ? qp : -1, feedback_flags, src_formats[0].format,
           dpb_formats[0].format, h264->stdSyntaxFlags);
    const uint32_t queue_families[2] = {encode_family, transfer_family};
    const uint32_t shared = encode_family == transfer_family ? 1 : 2;
    NEED(session_create(&session, &p, encode_family, src_formats[0].format, dpb_formats[0].format, extent, slots, 1,
                        &k->stdHeaderVersion) == VK_SUCCESS, "session");

    /* IDR then P frames, each the reference of the next; POC type 0. */
    StdVideoH264LevelIdc level = STD_VIDEO_H264_LEVEL_IDC_3_1;
    if ((unsigned)h264->maxLevelIdc < (unsigned)level) level = h264->maxLevelIdc;
    const bool baseline = chosen == STD_VIDEO_H264_PROFILE_IDC_BASELINE;
    const H264Sps sps = {.profile_idc = (uint8_t)chosen, .constraint_flags = chosen == STD_VIDEO_H264_PROFILE_IDC_HIGH ? 0 : 0x40,
                         .level_idc = (uint8_t)video_level_number(level), .chroma_format_idc = 1, .poc_type = 0,
                         .log2_max_poc_lsb_minus4 = 4, .max_num_ref_frames = 1, .frame_mbs_only = true,
                         .direct_8x8_inference = true, .width_mbs = ENCODE_WIDTH / 16, .height_map_units = ENCODE_HEIGHT / 16};
    const H264Pps pps = {.entropy_coding_mode = !baseline && (h264->stdSyntaxFlags & VK_VIDEO_ENCODE_H264_STD_ENTROPY_CODING_MODE_FLAG_SET_BIT_KHR),
                         .deblocking_filter_control = true};
    video_std_sps(&sps, &std_sps);
    video_std_pps(&pps, &std_pps);
    const VkVideoEncodeH264SessionParametersAddInfoKHR add = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR,
        .stdSPSCount = 1, .pStdSPSs = &std_sps, .stdPPSCount = 1, .pStdPPSs = &std_pps};
    const VkVideoEncodeH264SessionParametersCreateInfoKHR h264_parameters = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .maxStdSPSCount = 1, .maxStdPPSCount = 1, .pParametersAddInfo = &add};
    const VkVideoSessionParametersCreateInfoKHR parameters = {.sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .pNext = &h264_parameters, .videoSession = session.session};
    TRY(CreateVideoSessionParametersKHR, device, &parameters, NULL, &session.parameters);
    NEED(encoded_parameters(session.parameters, true, sps_bytes, &sps_size) == VK_SUCCESS, "encoded_sps");
    NEED(encoded_parameters(session.parameters, false, pps_bytes, &pps_size) == VK_SUCCESS, "encoded_pps");
    {
        H264Sps check_sps;
        H264Pps check_pps;
        const char *why = "ok";
        const bool parsed = parse_parameter_set(sps_bytes, sps_size, 7, &check_sps, NULL, &why) &&
                            parse_parameter_set(pps_bytes, pps_size, 8, NULL, &check_pps, &why);
        printf("VIDEO_ENCODE_PARAMETERS_PARSED codec=h264 ok=%d reason=\"%s\" profile=%u level=%u width_mbs=%u height_mbs=%u "
               "poc_type=%u cabac=%d\n", parsed, why, parsed ? check_sps.profile_idc : 0, parsed ? check_sps.level_idc : 0,
               parsed ? check_sps.width_mbs : 0, parsed ? check_sps.height_map_units : 0, parsed ? check_sps.poc_type : 0,
               parsed ? check_pps.entropy_coding_mode : 0);
        NEED(parsed, "encoded_parameters_unreadable");
    }

    const VkDeviceSize region = align_up(512 * 1024, k->minBitstreamBufferOffsetAlignment > k->minBitstreamBufferSizeAlignment ?
                                                     k->minBitstreamBufferOffsetAlignment : k->minBitstreamBufferSizeAlignment);
    NEED(buffer_create(&staging, frame_bytes * count, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, NULL, true) == VK_SUCCESS, "staging");
    for (unsigned i = 0; i < count; ++i) video_source_frame(staging.map + frame_bytes * i, ENCODE_WIDTH, ENCODE_HEIGHT, i);
    NEED(buffer_create(&bitstream, region * count, VK_BUFFER_USAGE_VIDEO_ENCODE_DST_BIT_KHR, &p.list, true) == VK_SUCCESS,
         "bitstream_buffer");
    NEED(image_create(&source, &src_formats[0], extent, count, VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                      VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR, &p.list, queue_families, shared) == VK_SUCCESS, "source_image");
    NEED(image_create(&dpb, &dpb_formats[0], extent, slots, VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR,
                      VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR, &p.list, queue_families, 1) == VK_SUCCESS, "dpb_image");
    const VkQueryPoolVideoEncodeFeedbackCreateInfoKHR feedback_info = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_VIDEO_ENCODE_FEEDBACK_CREATE_INFO_KHR, .pNext = &p.info,
        .encodeFeedbackFlags = feedback_flags};
    const VkQueryPoolCreateInfo query_info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .pNext = &feedback_info,
                                              .queryType = VK_QUERY_TYPE_VIDEO_ENCODE_FEEDBACK_KHR, .queryCount = count};
    TRY(CreateQueryPool, device, &query_info, NULL, &feedback);
    TRY(CreateSemaphore, device, &(VkSemaphoreCreateInfo){.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}, NULL, &uploaded);

    /* The source pictures go up on the transfer queue. */
    TRY(ResetCommandBuffer, transfer_cmd, 0);
    TRY(BeginCommandBuffer, transfer_cmd, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                                      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT});
    image_barrier(transfer_cmd, source.image, count, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    copy_regions(regions, count, extent);
    vk.CmdCopyBufferToImage(transfer_cmd, staging.buffer, source.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2 * count, regions);
    image_barrier(transfer_cmd, source.image, count, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR,
                  VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0);
    TRY(EndCommandBuffer, transfer_cmd);
    NEED(submit(transfer_queue, transfer_cmd, VK_NULL_HANDLE, uploaded, "upload") == VK_SUCCESS, "upload_submit");

    for (unsigned i = 0; i < count; ++i) {
        source_pictures[i] = (VkVideoPictureResourceInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
            .codedExtent = extent, .baseArrayLayer = i, .imageViewBinding = source.view};
        dpb_pictures[i] = (VkVideoPictureResourceInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
            .codedExtent = extent, .baseArrayLayer = i % slots, .imageViewBinding = dpb.view};
        references[i] = (StdVideoEncodeH264ReferenceInfo){
            .primary_pic_type = i ? STD_VIDEO_H264_PICTURE_TYPE_P : STD_VIDEO_H264_PICTURE_TYPE_IDR,
            .FrameNum = i, .PicOrderCnt = (int32_t)(2 * i)};
        slot_infos[i] = (VkVideoEncodeH264DpbSlotInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR,
                                                          .pStdReferenceInfo = &references[i]};
    }
    const VkVideoEncodeRateControlInfoKHR rate_control = {.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR,
        .rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR};
    stream = malloc(sps_size + pps_size + 8 + count * (region + 4));
    NEED(stream, "memory");
    append_annexb(stream, &stream_size, sps_bytes, sps_size);
    append_annexb(stream, &stream_size, pps_bytes, pps_size);
    for (unsigned i = 0; i < count; ++i) {
        const VkCommandBuffer command = encode_cmd;
        const int32_t slot = (int32_t)(i % slots), previous = i ? (int32_t)((i - 1) % slots) : -1;
        TRY(ResetCommandBuffer, command, 0);
        TRY(BeginCommandBuffer, command, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                                     .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT});
        if (i == 0)
            image_barrier(command, dpb.image, slots, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_ENCODE_DPB_KHR,
                          VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR,
                          VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR);
        else
            memory_barrier(command, VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR, VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR,
                           VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR,
                           VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR);
        vk.CmdResetQueryPool(command, feedback, i, 1);
        VkVideoReferenceSlotInfoKHR bound[2];
        uint32_t bound_count = 0;
        if (i)
            bound[bound_count++] = (VkVideoReferenceSlotInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
                .pNext = &slot_infos[i - 1], .slotIndex = previous, .pPictureResource = &dpb_pictures[i - 1]};
        bound[bound_count++] = (VkVideoReferenceSlotInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
            .slotIndex = -1, .pPictureResource = &dpb_pictures[i]};
        /* After the first scope the rate control state is the one set below, and is restated. */
        const VkVideoBeginCodingInfoKHR coding = {.sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR,
            .pNext = i && constant_qp ? &rate_control : NULL, .videoSession = session.session,
            .videoSessionParameters = session.parameters, .referenceSlotCount = bound_count, .pReferenceSlots = bound};
        vk.CmdBeginVideoCodingKHR(command, &coding);
        if (i == 0) {
            const VkVideoCodingControlInfoKHR control = {.sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR,
                .pNext = constant_qp ? &rate_control : NULL,
                .flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR | (constant_qp ? VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR : 0)};
            vk.CmdControlVideoCodingKHR(command, &control);
        }
        vk.CmdBeginQuery(command, feedback, i, 0);
        StdVideoEncodeH264ReferenceListsInfo lists = {0};
        memset(lists.RefPicList0, STD_VIDEO_H264_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList0));
        memset(lists.RefPicList1, STD_VIDEO_H264_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList1));
        if (i) lists.RefPicList0[0] = (uint8_t)previous;
        const StdVideoEncodeH264PictureInfo picture = {
            .flags = {.IdrPicFlag = i == 0, .is_reference = 1},
            .primary_pic_type = i ? STD_VIDEO_H264_PICTURE_TYPE_P : STD_VIDEO_H264_PICTURE_TYPE_IDR,
            .frame_num = i, .PicOrderCnt = (int32_t)(2 * i), .pRefLists = &lists};
        const StdVideoEncodeH264SliceHeader slice = {
            .slice_type = i ? STD_VIDEO_H264_SLICE_TYPE_P : STD_VIDEO_H264_SLICE_TYPE_I,
            .cabac_init_idc = STD_VIDEO_H264_CABAC_INIT_IDC_0,
            .disable_deblocking_filter_idc = (StdVideoH264DisableDeblockingFilterIdc)0}; /* the filter runs */
        const VkVideoEncodeH264NaluSliceInfoKHR nalu = {.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_NALU_SLICE_INFO_KHR,
            .constantQp = constant_qp ? qp : 0, .pStdSliceHeader = &slice};
        const VkVideoEncodeH264PictureInfoKHR h264_picture = {.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR,
            .naluSliceEntryCount = 1, .pNaluSliceEntries = &nalu, .pStdPictureInfo = &picture};
        const VkVideoReferenceSlotInfoKHR setup = {.sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
            .pNext = &slot_infos[i], .slotIndex = slot, .pPictureResource = &dpb_pictures[i]};
        const VkVideoEncodeInfoKHR encode = {.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR, .pNext = &h264_picture,
            .dstBuffer = bitstream.buffer, .dstBufferOffset = region * i, .dstBufferRange = region,
            .srcPictureResource = source_pictures[i], .pSetupReferenceSlot = &setup,
            .referenceSlotCount = i != 0, .pReferenceSlots = i ? &bound[0] : NULL};
        vk.CmdEncodeVideoKHR(command, &encode);
        vk.CmdEndQuery(command, feedback, i);
        vk.CmdEndVideoCodingKHR(command, &(VkVideoEndCodingInfoKHR){.sType = VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR});
        memory_barrier(command, VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR, VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR,
                       VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        TRY(EndCommandBuffer, command);
        NEED(submit(encode_queue, command, i == 0 ? uploaded : VK_NULL_HANDLE, VK_NULL_HANDLE, "encode") == VK_SUCCESS,
             "encode_submit");
        /* 32-bit results, as FFmpeg reads them (vulkan_encode.c): offset, bytes, status. With
         * VK_QUERY_RESULT_64_BIT NVIDIA 620.85.02 put the bytes in the upper half of the first word. */
        uint32_t values[4] = {0};
        const VkResult got = VKR(GetQueryPoolResults, device, feedback, i, 1, sizeof(values), values, sizeof(values),
                                 VK_QUERY_RESULT_WITH_STATUS_BIT_KHR);
        unsigned at = 0;
        const uint64_t offset = feedback_flags & VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BUFFER_OFFSET_BIT_KHR ? values[at++] : 0;
        const uint64_t bytes = values[at++];
        const int64_t status = (int32_t)values[at];
        printf("VIDEO_ENCODE_FRAME codec=h264 index=%u type=%s offset=%llu bytes=%llu status=%lld\n", i, i ? "P" : "IDR",
               (unsigned long long)offset, (unsigned long long)bytes, (long long)status);
        NEED(got == VK_SUCCESS && status == VK_QUERY_RESULT_STATUS_COMPLETE_KHR && bytes && offset + bytes <= region,
             "encode_feedback");
        buffer_read(&bitstream);
        append_annexb(stream, &stream_size, bitstream.map + region * i + offset, bytes);
        total += bytes;
    }
    write_file("h264_encode.h264", stream, stream_size);
    write_file("h264_encode_source.nv12", staging.map, frame_bytes * count);
    printf("VIDEO_ENCODE codec=h264 profile=%d frames=%u width=%u height=%u qp=%d rate_control=%s slice_bytes=%zu file_bytes=%zu "
           "result=encoded\n", chosen, count, extent.width, extent.height, constant_qp ? qp : -1,
           constant_qp ? "disabled" : "default", total, stream_size);
    rc = PASS;
done:
    if (rc && device) (void)VKR(DeviceWaitIdle, device);
    {
        uint8_t *frames = rc == PASS ? malloc(frame_bytes * count) : NULL;
        if (frames) memcpy(frames, staging.map, frame_bytes * count);
        if (uploaded) vk.DestroySemaphore(device, uploaded, NULL);
        if (feedback) vk.DestroyQueryPool(device, feedback, NULL);
        image_destroy(&dpb);
        image_destroy(&source);
        buffer_destroy(&bitstream);
        buffer_destroy(&staging);
        session_destroy(&session);
        if (rc == PASS) {
            double psnr = 0;
            const int back = frames ? (decode_family != NONE &&
                                       (family_video[decode_family].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR)
                                           ? decode_back(stream, stream_size, frames, count, &psnr) : UNSUPPORTED) : FAIL;
            if (back == FAIL) rc = FAIL;
            printf("VIDEO_ENCODE codec=h264 decode_back=%s result=%s\n", back == PASS ? "pass" : back == FAIL ? "fail" : "skipped",
                   rc == PASS ? "pass" : "fail");
        } else {
            printf("VIDEO_ENCODE codec=h264 result=fail\n");
        }
        free(frames);
    }
    free(stream);
    return rc;
}

/* ---- instance and device ------------------------------------------------------------ */

static int setup(PFN_vk_icdGetInstanceProcAddr icd, PFN_vkGetInstanceProcAddr loader)
{
    int rc = 1;
    ctx = "setup";
    vk.GetInstanceProcAddr = loader;
    vk.CreateInstance = (PFN_vkCreateInstance)loader(VK_NULL_HANDLE, "vkCreateInstance");
    vk.EnumerateInstanceVersion = (PFN_vkEnumerateInstanceVersion)loader(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    NEED(vk.CreateInstance && vk.EnumerateInstanceVersion, "loader_entry_points");
    uint32_t loader_version = 0;
    TRY(EnumerateInstanceVersion, &loader_version);
    const VkDirectDriverLoadingInfoLUNARG driver = {.sType = VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_INFO_LUNARG,
                                                    .pfnGetInstanceProcAddr = icd};
    const VkDirectDriverLoadingListLUNARG drivers = {.sType = VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_LIST_LUNARG,
        .mode = VK_DIRECT_DRIVER_LOADING_MODE_EXCLUSIVE_LUNARG, .driverCount = 1, .pDrivers = &driver};
    const VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "Ready video probe",
                                           .apiVersion = VK_API_VERSION_1_3};
    const char *const instance_extensions[] = {VK_LUNARG_DIRECT_DRIVER_LOADING_EXTENSION_NAME};
    const VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pNext = &drivers,
        .pApplicationInfo = &application, .enabledExtensionCount = 1, .ppEnabledExtensionNames = instance_extensions};
    TRY(CreateInstance, &instance_info, NULL, &instance);
#define LOAD_INSTANCE(name) vk.name = (PFN_vk##name)loader(instance, "vk" #name); \
    if (!vk.name) { printf("VIDEO_FAIL ctx=setup reason=missing function=vk%s\n", #name); goto done; }
    INSTANCE_FUNCS(LOAD_INSTANCE)
    uint32_t count = 1;
    VkResult r = VKR(EnumeratePhysicalDevices, instance, &count, &gpu);
    NEED((r == VK_SUCCESS || r == VK_INCOMPLETE) && count >= 1 && gpu, "no_physical_device");
    vk.GetPhysicalDeviceProperties(gpu, &props);
    vk.GetPhysicalDeviceMemoryProperties(gpu, &memory_props);
    printf("VIDEO_GPU vendor=0x%04x device=0x%04x name=\"%s\" driver=0x%x api=%u.%u.%u loader=%u.%u.%u\n", props.vendorID,
           props.deviceID, props.deviceName, props.driverVersion, VK_API_VERSION_MAJOR(props.apiVersion),
           VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion), VK_API_VERSION_MAJOR(loader_version),
           VK_API_VERSION_MINOR(loader_version), VK_API_VERSION_PATCH(loader_version));
    NEED(props.apiVersion >= VK_API_VERSION_1_3, "device_below_vulkan_1_3");

    uint32_t extension_count = 0;
    TRY(EnumerateDeviceExtensionProperties, gpu, NULL, &extension_count, NULL);
    VkExtensionProperties *extensions = calloc(extension_count ? extension_count : 1, sizeof(*extensions));
    NEED(extensions, "memory");
    r = VKR(EnumerateDeviceExtensionProperties, gpu, NULL, &extension_count, extensions);
    printf("VIDEO_EXTENSIONS count=%u video=", extension_count);
    bool any = false;
    for (uint32_t i = 0; r == VK_SUCCESS && i < extension_count; ++i) {
        for (unsigned e = 0; e < EXT_COUNT; ++e)
            if (!strcmp(extensions[i].extensionName, extension_names[e])) has_extension[e] = true;
        if (strstr(extensions[i].extensionName, "video")) {
            printf("%s%s:%u", any ? "," : "", extensions[i].extensionName, extensions[i].specVersion);
            any = true;
        }
    }
    printf("%s\n", any ? "" : "none");
    free(extensions);
    NEED(r == VK_SUCCESS, "extensions");

    family_count = MAX_FAMILIES;
    for (uint32_t i = 0; i < MAX_FAMILIES; ++i) {
        family_status[i] = (VkQueueFamilyQueryResultStatusPropertiesKHR){.sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_QUERY_RESULT_STATUS_PROPERTIES_KHR};
        family_video[i] = (VkQueueFamilyVideoPropertiesKHR){.sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR,
                                                            .pNext = &family_status[i]};
        families[i] = (VkQueueFamilyProperties2){.sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2,
                                                 .pNext = has_extension[EXT_QUEUE] ? &family_video[i] : NULL};
    }
    vk.GetPhysicalDeviceQueueFamilyProperties2(gpu, &family_count, families);
    for (uint32_t i = 0; i < family_count; ++i) {
        const VkQueueFlags flags = families[i].queueFamilyProperties.queueFlags;
        printf("VIDEO_QUEUE family=%u flags=0x%x count=%u graphics=%d compute=%d transfer=%d decode=%d encode=%d ops=0x%x "
               "result_status=%d timestamp_bits=%u\n", i, flags, families[i].queueFamilyProperties.queueCount,
               !!(flags & VK_QUEUE_GRAPHICS_BIT), !!(flags & VK_QUEUE_COMPUTE_BIT), !!(flags & VK_QUEUE_TRANSFER_BIT),
               !!(flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR), !!(flags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR),
               family_video[i].videoCodecOperations, family_status[i].queryResultStatusSupport,
               families[i].queueFamilyProperties.timestampValidBits);
        if (transfer_family == NONE && (flags & VK_QUEUE_GRAPHICS_BIT)) transfer_family = i;
        if (decode_family == NONE && (flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) &&
            (family_video[i].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR)) decode_family = i;
        if (encode_family == NONE && (flags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) &&
            (family_video[i].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR)) encode_family = i;
    }
    for (uint32_t i = 0; i < family_count && transfer_family == NONE; ++i)
        if (families[i].queueFamilyProperties.queueFlags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) transfer_family = i;
    if (!has_extension[EXT_DECODE] || !has_extension[EXT_DECODE_H264]) decode_family = NONE;
    if (!has_extension[EXT_ENCODE] || !has_extension[EXT_ENCODE_H264]) encode_family = NONE;
    printf("VIDEO_FAMILIES transfer=%d decode=%d encode=%d\n", (int)transfer_family, (int)decode_family, (int)encode_family);
    NEED(transfer_family != NONE, "no_transfer_family");
    if (has_extension[EXT_QUEUE]) report_caps();
    ctx = "setup";

    VkPhysicalDeviceVulkan13Features supported13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceFeatures2 supported = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &supported13};
    vk.GetPhysicalDeviceFeatures2(gpu, &supported);
    NEED(supported13.synchronization2, "no_synchronization2");
    const float priority = 1;
    VkDeviceQueueCreateInfo queues[3];
    uint32_t queue_count = 0;
    const uint32_t wanted[3] = {transfer_family, decode_family, encode_family};
    for (unsigned i = 0; i < 3; ++i) {
        bool seen = wanted[i] == NONE;
        for (uint32_t j = 0; j < queue_count; ++j) seen |= queues[j].queueFamilyIndex == wanted[i];
        if (!seen)
            queues[queue_count++] = (VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                .queueFamilyIndex = wanted[i], .queueCount = 1, .pQueuePriorities = &priority};
    }
    const char *device_extensions[8];
    uint32_t device_extension_count = 0;
    if (decode_family != NONE || encode_family != NONE) device_extensions[device_extension_count++] = VK_KHR_VIDEO_QUEUE_EXTENSION_NAME;
    if (decode_family != NONE) {
        device_extensions[device_extension_count++] = VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME;
        device_extensions[device_extension_count++] = VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME;
    }
    if (encode_family != NONE) {
        device_extensions[device_extension_count++] = VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME;
        device_extensions[device_extension_count++] = VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME;
    }
    VkPhysicalDeviceVulkan13Features enable13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                                 .synchronization2 = VK_TRUE};
    const VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &enable13,
        .queueCreateInfoCount = queue_count, .pQueueCreateInfos = queues,
        .enabledExtensionCount = device_extension_count, .ppEnabledExtensionNames = device_extensions};
    TRY(CreateDevice, gpu, &device_info, NULL, &device);
    const bool video = decode_family != NONE || encode_family != NONE;
#define LOAD_DEVICE(name) vk.name = (PFN_vk##name)vk.GetDeviceProcAddr(device, "vk" #name); \
    if (!vk.name && (strstr(#name, "Decode") ? decode_family != NONE : strstr(#name, "Video") ? video : true)) { \
        printf("VIDEO_FAIL ctx=setup reason=missing function=vk%s\n", #name); goto done; }
    DEVICE_FUNCS(LOAD_DEVICE)
#define LOAD_OPTIONAL(name) vk.name = encode_family != NONE ? (PFN_vk##name)vk.GetDeviceProcAddr(device, "vk" #name) : NULL;
    ENCODE_FUNCS(LOAD_OPTIONAL)
    const struct { uint32_t family; VkQueue *queue; VkCommandPool *pool; VkCommandBuffer *command; } roles[3] = {
        {transfer_family, &transfer_queue, &transfer_pool, &transfer_cmd},
        {decode_family, &decode_queue, &decode_pool, &decode_cmd},
        {encode_family, &encode_queue, &encode_pool, &encode_cmd}};
    for (unsigned i = 0; i < 3; ++i) {
        if (roles[i].family == NONE) continue;
        vk.GetDeviceQueue(device, roles[i].family, 0, roles[i].queue);
        const VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = roles[i].family};
        TRY(CreateCommandPool, device, &pool, NULL, roles[i].pool);
        const VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = *roles[i].pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        TRY(AllocateCommandBuffers, device, &allocate, roles[i].command);
    }
    TRY(CreateFence, device, &(VkFenceCreateInfo){.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}, NULL, &fence);
    rc = 0;
done:
    return rc;
}

static void teardown(void)
{
    ctx = "teardown";
    if (device) {
        (void)VKR(DeviceWaitIdle, device);
        if (fence) vk.DestroyFence(device, fence, NULL);
        if (transfer_pool) vk.DestroyCommandPool(device, transfer_pool, NULL);
        if (decode_pool) vk.DestroyCommandPool(device, decode_pool, NULL);
        if (encode_pool) vk.DestroyCommandPool(device, encode_pool, NULL);
        vk.DestroyDevice(device, NULL);
        device = VK_NULL_HANDLE;
    }
    if (instance && vk.DestroyInstance) vk.DestroyInstance(instance, NULL);
    instance = VK_NULL_HANDLE;
    printf("VIDEO_CLOSED\n");
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *driver_path = NULL, *backend_path = NULL, *loader_path = NULL;
    if (argc == 5 && !strcmp(argv[1], "--icd")) { driver_path = argv[2]; loader_path = argv[3]; outdir = argv[4]; }
    else if (argc == 4 && *argv[1] != '-') { backend_path = argv[1]; loader_path = argv[2]; outdir = argv[3]; }
    else {
        fprintf(stderr, "usage: video-probe CLIENT_BACKEND LOADER OUTDIR | video-probe --icd DRIVER LOADER OUTDIR\n");
        return 64;
    }
    /* A driver that never returns ends this process, not the owner. */
    alarm(240);
    PFN_vk_icdGetInstanceProcAddr resolver = NULL;
    ReadyDirectVulkanBackendV1 backend = {.version = READY_DIRECT_VULKAN_BACKEND_VERSION, .size = sizeof(backend)};
    if (backend_path) {
        void *library = dlopen(backend_path, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        if (!library) { printf("VIDEO_PROBE load=\"%s\"\n", dlerror()); return 65; }
        ReadyDirectVulkanAcquireBackendV1 acquire = (ReadyDirectVulkanAcquireBackendV1)dlsym(library, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL);
        if (!acquire) return 66;
        const VkResult got = acquire(&backend);
        printf("VIDEO_PROBE driver=%d vendor=0x%04x device=0x%04x\n", got, backend.vendor_id, backend.device_id);
        if (got != VK_SUCCESS || !backend.icd_resolver) return 67;
        resolver = backend.icd_resolver;
    } else {
        void *library = dlopen(driver_path, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        if (!library) { printf("VIDEO_PROBE load=\"%s\"\n", dlerror()); return 65; }
        resolver = (PFN_vk_icdGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
        printf("VIDEO_PROBE driver=%s offline=1\n", resolver ? "loaded" : "missing");
        if (!resolver) return 66;
    }
    void *loader = dlopen(loader_path, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!loader) { printf("VIDEO_PROBE loader=\"%s\"\n", dlerror()); return 68; }
    PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(loader, "vkGetInstanceProcAddr");
    if (!get) return 68;
    int decode = FAIL, encode = FAIL;
    const int ready = setup(resolver, get);
    if (!ready) {
        decode = test_decode_pcm();
        encode = test_encode_h264();
    }
    teardown();
    if (backend.release) backend.release(backend.context);
    const char *const names[] = {"pass", "fail"};
    const bool failed = ready || decode == FAIL || encode == FAIL;
    const bool nothing = !ready && decode == UNSUPPORTED && encode == UNSUPPORTED;
    printf("VIDEO_PROBE setup=%s decode_h264=%s encode_h264=%s result=%s\n", ready ? "fail" : "pass",
           decode == UNSUPPORTED ? "unsupported" : names[decode != PASS], encode == UNSUPPORTED ? "unsupported" : names[encode != PASS],
           failed ? "fail" : nothing ? "nothing_supported" : "pass");
    return failed ? 1 : nothing ? 2 : 0;
}
