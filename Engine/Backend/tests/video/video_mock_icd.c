/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * A Vulkan driver without a GPU for the offline run of video_probe.c. It offers
 * one graphics family, one H.264 decode family and one H.264 encode family, and
 * implements the calls the probe makes, through the Khronos loader in direct
 * driver mode, as the real driver is opened.
 *
 * It decodes exactly the subset of h264_pcm.c (I_PCM and P_Skip): what it
 * returns for the probe's I_PCM stream is the reference picture, so a wrong
 * reference slot, POC, frame_num, layer or copy shows up as wrong bytes. Its
 * "encoder" writes every macroblock as I_PCM, so the encoded stream is lossless
 * and ffmpeg can check it offline.
 *
 * It also checks rules a real driver may enforce by crashing or hanging:
 * layouts of every layer, the session reset before the first coding command,
 * bound and active DPB slots, query resets outside a coding scope, the rate
 * control state restated in later scopes, bitstream alignment, the queue
 * family of each command. For H.264 the active DPB slots must stay a DPB: no
 * two of them may hold the same frame_num and POC (NVIDIA 620.85.02 refuses the
 * decode with VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR when a slot retired by an
 * IDR is left active with a picture the new one repeats), and each decode gets
 * the whole reference set of the sliding window, as FFmpeg passes it. Each violation prints MOCK_ERROR; the device's
 * destruction prints MOCK_SUMMARY errors=N.
 *
 * MOCK_VIDEO_DPB=coincide|distinct|both (default both) sets the decode output
 * modes it offers; MOCK_VIDEO_NO_ENCODE=1 offers no encoder (like RADV on UVD);
 * MOCK_VIDEO_ENCODE_SLOTS=N offers N encode DPB slots, so slots are reused. */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <vulkan/vk_icd.h>
#include "h264_pcm.h"
#include "video_std.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXPORT __attribute__((visibility("default")))
enum { FAMILY_GRAPHICS, FAMILY_DECODE, FAMILY_ENCODE, FAMILIES };
enum { ALIGN = 256, MAX_SLOTS = 17, MAX_BOUND = 18, MAX_LAYERS = 64 };

static unsigned errors;
static void mock_error(const char *format, ...)
{
    va_list list;
    va_start(list, format);
    printf("MOCK_ERROR ");
    vprintf(format, list);
    printf("\n");
    va_end(list);
    ++errors;
}

static bool no_encode(void) { const char *v = getenv("MOCK_VIDEO_NO_ENCODE"); return v && *v == '1'; }
static VkVideoDecodeCapabilityFlagsKHR decode_modes(void)
{
    const char *v = getenv("MOCK_VIDEO_DPB");
    if (v && !strcmp(v, "coincide")) return VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR;
    if (v && !strcmp(v, "distinct")) return VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR;
    return VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR | VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR;
}

/* ---- objects ---------------------------------------------------------------------- */

struct VkInstance_T { VK_LOADER_DATA loader; };
struct VkPhysicalDevice_T { VK_LOADER_DATA loader; };
struct VkQueue_T { VK_LOADER_DATA loader; uint32_t family; };
struct VkDevice_T { VK_LOADER_DATA loader; struct VkQueue_T queues[FAMILIES]; bool encode; };
struct VkDeviceMemory_T { uint8_t *data; VkDeviceSize size; uint32_t type; };
struct VkBuffer_T { VkDeviceSize size; VkBufferUsageFlags usage; VkDeviceMemory memory; VkDeviceSize offset; bool video; };
struct VkImage_T {
    VkFormat format; VkExtent3D extent; uint32_t layers; VkImageUsageFlags usage; VkDeviceMemory memory; VkDeviceSize offset;
    VkImageLayout layout[MAX_LAYERS]; bool video_profile;
};
struct VkImageView_T { VkImage image; uint32_t base, count; VkImageViewType type; VkImageUsageFlags usage; };
struct VkFence_T { bool signaled; };
struct VkSemaphore_T { bool signaled, timeline; uint64_t value; };
typedef struct { bool available; int64_t status; uint64_t offset, bytes; bool reset; bool active; } MockQuery;
struct VkQueryPool_T { VkQueryType type; uint32_t count; VkVideoEncodeFeedbackFlagsKHR feedback; MockQuery *queries; };
typedef struct { bool active; VkImage image; uint32_t layer; uint16_t frame_num; int32_t poc; } MockSlot;
struct VkVideoSessionKHR_T {
    VkVideoCodecOperationFlagBitsKHR op; uint32_t family, max_slots, max_refs; VkExtent2D extent;
    bool reset, bound_memory, in_scope; VkVideoEncodeRateControlModeFlagBitsKHR rate_control;
    MockSlot slots[MAX_SLOTS]; H264PocState poc;
    uint16_t ref_frame_num[16]; int32_t ref_poc[16]; unsigned ref_count; /* the H.264 reference set */
};
struct VkVideoSessionParametersKHR_T {
    VkVideoSessionKHR session; bool has_sps, has_pps;
    StdVideoH264SequenceParameterSet sps; StdVideoH264PictureParameterSet pps;
};
struct VkCommandPool_T { uint32_t family; };

typedef enum { C_BARRIER, C_COPY_B2I, C_COPY_I2B, C_RESET_QUERY, C_BEGIN_QUERY, C_END_QUERY, C_BEGIN_CODING, C_CONTROL,
               C_DECODE, C_ENCODE, C_END_CODING } CommandKind;
typedef struct { VkImageView view; uint32_t layer; int32_t slot; StdVideoDecodeH264ReferenceInfo decode; StdVideoEncodeH264ReferenceInfo encode; bool has_info; } MockPicture;
typedef struct {
    CommandKind kind;
    VkImage image; VkBuffer buffer; VkImageLayout layout; uint32_t base, count; VkImageLayout from, to;
    VkBufferImageCopy regions[32]; uint32_t region_count;
    VkQueryPool pool; uint32_t query;
    VkVideoSessionKHR session; VkVideoSessionParametersKHR parameters;
    MockPicture bound[MAX_BOUND]; uint32_t bound_count;
    bool has_rate_control; VkVideoEncodeRateControlModeFlagBitsKHR rate_control; VkVideoCodingControlFlagsKHR control;
    VkDeviceSize offset, range;
    MockPicture target, setup, refs[16]; uint32_t ref_count; bool has_setup;
    StdVideoDecodeH264PictureInfo decode_info; uint32_t slice_offsets[8]; uint32_t slices;
    StdVideoEncodeH264PictureInfo encode_info; StdVideoEncodeH264ReferenceListsInfo lists; bool has_lists;
    StdVideoEncodeH264SliceHeader slice_header; int32_t qp; uint32_t slice_entries;
} MockCommand;
struct VkCommandBuffer_T {
    VK_LOADER_DATA loader; uint32_t family; MockCommand *commands; size_t count, cap; bool recording, in_scope;
};

static struct VkInstance_T the_instance = {.loader = {ICD_LOADER_MAGIC}};
static struct VkPhysicalDevice_T the_gpu = {.loader = {ICD_LOADER_MAGIC}};

static void *zalloc(size_t size) { return calloc(1, size); }

static const void *find_next(const void *chain, VkStructureType type)
{
    for (const VkBaseInStructure *s = chain; s; s = s->pNext) if (s->sType == type) return s;
    return NULL;
}

static uint8_t *image_layer(VkImage image, uint32_t layer)
{
    const size_t frame = (size_t)image->extent.width * image->extent.height * 3 / 2;
    return image->memory->data + image->offset + frame * layer;
}

/* ---- instance level ------------------------------------------------------------------ */

static VkResult VKAPI_CALL mock_EnumerateInstanceVersion(uint32_t *version) { *version = VK_API_VERSION_1_3; return VK_SUCCESS; }

static VkResult VKAPI_CALL mock_EnumerateInstanceExtensionProperties(const char *layer, uint32_t *count, VkExtensionProperties *props)
{
    (void)layer; (void)props;
    *count = 0;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mock_CreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *a, VkInstance *out)
{
    (void)a;
    if (info->pApplicationInfo && info->pApplicationInfo->apiVersion < VK_API_VERSION_1_3) mock_error("instance below 1.3");
    *out = &the_instance;
    return VK_SUCCESS;
}

static void VKAPI_CALL mock_DestroyInstance(VkInstance instance, const VkAllocationCallbacks *a) { (void)instance; (void)a; }

static VkResult VKAPI_CALL mock_EnumeratePhysicalDevices(VkInstance instance, uint32_t *count, VkPhysicalDevice *out)
{
    (void)instance;
    if (!out) { *count = 1; return VK_SUCCESS; }
    if (*count < 1) return VK_INCOMPLETE;
    *count = 1;
    out[0] = &the_gpu;
    return VK_SUCCESS;
}

static void VKAPI_CALL mock_GetPhysicalDeviceProperties(VkPhysicalDevice gpu, VkPhysicalDeviceProperties *p)
{
    (void)gpu;
    memset(p, 0, sizeof(*p));
    p->apiVersion = VK_API_VERSION_1_3;
    p->driverVersion = 1;
    p->vendorID = 0x10005; /* VK_VENDOR_ID_MESA-like, not a PCI vendor */
    p->deviceID = 0x0d1d;
    p->deviceType = VK_PHYSICAL_DEVICE_TYPE_CPU;
    snprintf(p->deviceName, sizeof(p->deviceName), "Ready video mock");
    p->limits.maxImageDimension2D = 16384;
    p->limits.maxImageArrayLayers = 2048;
    p->limits.nonCoherentAtomSize = 64;
    p->limits.optimalBufferCopyOffsetAlignment = 16;
}

static void VKAPI_CALL mock_GetPhysicalDeviceProperties2(VkPhysicalDevice gpu, VkPhysicalDeviceProperties2 *p)
{
    mock_GetPhysicalDeviceProperties(gpu, &p->properties);
}

static void VKAPI_CALL mock_GetPhysicalDeviceFeatures(VkPhysicalDevice gpu, VkPhysicalDeviceFeatures *f) { (void)gpu; memset(f, 0, sizeof(*f)); }

static void VKAPI_CALL mock_GetPhysicalDeviceFeatures2(VkPhysicalDevice gpu, VkPhysicalDeviceFeatures2 *f)
{
    mock_GetPhysicalDeviceFeatures(gpu, &f->features);
    for (VkBaseOutStructure *s = f->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES)
            ((VkPhysicalDeviceVulkan13Features *)s)->synchronization2 = VK_TRUE;
}

static void family_properties(uint32_t i, VkQueueFamilyProperties *p)
{
    static const VkQueueFlags flags[FAMILIES] = {VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT,
                                                 VK_QUEUE_VIDEO_DECODE_BIT_KHR, VK_QUEUE_VIDEO_ENCODE_BIT_KHR};
    *p = (VkQueueFamilyProperties){.queueFlags = flags[i], .queueCount = 1, .timestampValidBits = 64,
                                   .minImageTransferGranularity = {1, 1, 1}};
}

static uint32_t family_total(void) { return no_encode() ? 2 : 3; }

static void VKAPI_CALL mock_GetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice gpu, uint32_t *count, VkQueueFamilyProperties *p)
{
    (void)gpu;
    if (!p) { *count = family_total(); return; }
    if (*count > family_total()) *count = family_total();
    for (uint32_t i = 0; i < *count; ++i) family_properties(i, &p[i]);
}

static void VKAPI_CALL mock_GetPhysicalDeviceQueueFamilyProperties2(VkPhysicalDevice gpu, uint32_t *count, VkQueueFamilyProperties2 *p)
{
    (void)gpu;
    if (!p) { *count = family_total(); return; }
    if (*count > family_total()) *count = family_total();
    for (uint32_t i = 0; i < *count; ++i) {
        family_properties(i, &p[i].queueFamilyProperties);
        for (VkBaseOutStructure *s = p[i].pNext; s; s = s->pNext) {
            if (s->sType == VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR)
                ((VkQueueFamilyVideoPropertiesKHR *)s)->videoCodecOperations =
                    i == FAMILY_DECODE ? VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR | VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR
                    : i == FAMILY_ENCODE ? VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR : 0;
            if (s->sType == VK_STRUCTURE_TYPE_QUEUE_FAMILY_QUERY_RESULT_STATUS_PROPERTIES_KHR)
                ((VkQueueFamilyQueryResultStatusPropertiesKHR *)s)->queryResultStatusSupport = i != FAMILY_GRAPHICS;
        }
    }
}

static void VKAPI_CALL mock_GetPhysicalDeviceMemoryProperties(VkPhysicalDevice gpu, VkPhysicalDeviceMemoryProperties *m)
{
    (void)gpu;
    memset(m, 0, sizeof(*m));
    m->memoryTypeCount = 2;
    m->memoryTypes[0] = (VkMemoryType){VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0};
    m->memoryTypes[1] = (VkMemoryType){VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0};
    m->memoryHeapCount = 1;
    m->memoryHeaps[0] = (VkMemoryHeap){1ull << 30, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
}

static void VKAPI_CALL mock_GetPhysicalDeviceMemoryProperties2(VkPhysicalDevice gpu, VkPhysicalDeviceMemoryProperties2 *m)
{
    mock_GetPhysicalDeviceMemoryProperties(gpu, &m->memoryProperties);
}

static void VKAPI_CALL mock_GetPhysicalDeviceFormatProperties(VkPhysicalDevice gpu, VkFormat format, VkFormatProperties *p)
{
    (void)gpu; (void)format;
    memset(p, 0, sizeof(*p));
}

/* Required by the loader, never used by the probe. */
static VkResult VKAPI_CALL mock_GetPhysicalDeviceImageFormatProperties(VkPhysicalDevice gpu, VkFormat format, VkImageType type,
    VkImageTiling tiling, VkImageUsageFlags usage, VkImageCreateFlags flags, VkImageFormatProperties *p)
{
    (void)gpu; (void)format; (void)type; (void)tiling; (void)usage; (void)flags;
    memset(p, 0, sizeof(*p));
    return VK_ERROR_FORMAT_NOT_SUPPORTED;
}

static void VKAPI_CALL mock_GetPhysicalDeviceSparseImageFormatProperties(VkPhysicalDevice gpu, VkFormat format, VkImageType type,
    VkSampleCountFlagBits samples, VkImageUsageFlags usage, VkImageTiling tiling, uint32_t *count, VkSparseImageFormatProperties *p)
{
    (void)gpu; (void)format; (void)type; (void)samples; (void)usage; (void)tiling; (void)p;
    *count = 0;
}

static VkResult VKAPI_CALL mock_EnumerateDeviceLayerProperties(VkPhysicalDevice gpu, uint32_t *count, VkLayerProperties *p)
{
    (void)gpu; (void)p;
    *count = 0;
    return VK_SUCCESS;
}

static const char *const device_extensions[] = {
    VK_KHR_VIDEO_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
    VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
    VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME};
static uint32_t extension_total(void) { return no_encode() ? 5 : 7; }

static VkResult VKAPI_CALL mock_EnumerateDeviceExtensionProperties(VkPhysicalDevice gpu, const char *layer, uint32_t *count,
                                                                    VkExtensionProperties *p)
{
    (void)gpu; (void)layer;
    const uint32_t total = extension_total();
    if (!p) { *count = total; return VK_SUCCESS; }
    const uint32_t n = *count < total ? *count : total;
    for (uint32_t i = 0; i < n; ++i) {
        memset(&p[i], 0, sizeof(p[i]));
        snprintf(p[i].extensionName, sizeof(p[i].extensionName), "%s", device_extensions[i]);
        p[i].specVersion = 1;
    }
    *count = n;
    return n < total ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkVideoCodecOperationFlagsKHR offered_operations(void)
{
    return VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR | VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR |
           (no_encode() ? 0 : VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR);
}

static VkResult check_profile(const VkVideoProfileInfoKHR *p)
{
    if (!p || p->sType != VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR) { mock_error("missing video profile"); return VK_ERROR_INITIALIZATION_FAILED; }
    if (!(p->videoCodecOperation & offered_operations())) return VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR;
    if (p->chromaSubsampling != VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR || p->lumaBitDepth != VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR ||
        p->chromaBitDepth != VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    if (p->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
        const VkVideoDecodeH264ProfileInfoKHR *h = find_next(p->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR);
        if (!h) { mock_error("decode H.264 profile without its codec structure"); return VK_ERROR_INITIALIZATION_FAILED; }
        if (h->pictureLayout != VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        if (h->stdProfileIdc != STD_VIDEO_H264_PROFILE_IDC_BASELINE && h->stdProfileIdc != STD_VIDEO_H264_PROFILE_IDC_MAIN &&
            h->stdProfileIdc != STD_VIDEO_H264_PROFILE_IDC_HIGH) return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    }
    if (p->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
        const VkVideoEncodeH264ProfileInfoKHR *h = find_next(p->pNext, VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR);
        if (!h) { mock_error("encode H.264 profile without its codec structure"); return VK_ERROR_INITIALIZATION_FAILED; }
        if (h->stdProfileIdc != STD_VIDEO_H264_PROFILE_IDC_MAIN && h->stdProfileIdc != STD_VIDEO_H264_PROFILE_IDC_HIGH)
            return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    }
    if (p->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR &&
        !find_next(p->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR)) {
        mock_error("decode H.265 profile without its codec structure");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mock_GetPhysicalDeviceVideoCapabilitiesKHR(VkPhysicalDevice gpu, const VkVideoProfileInfoKHR *profile,
                                                                      VkVideoCapabilitiesKHR *caps)
{
    (void)gpu;
    const VkResult r = check_profile(profile);
    if (r) return r;
    const bool encode = profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
    caps->flags = VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR;
    caps->minBitstreamBufferOffsetAlignment = ALIGN;
    caps->minBitstreamBufferSizeAlignment = ALIGN;
    caps->pictureAccessGranularity = (VkExtent2D){16, 16};
    caps->minCodedExtent = (VkExtent2D){48, 32};
    caps->maxCodedExtent = (VkExtent2D){4096, 4096};
    caps->maxDpbSlots = MAX_SLOTS;
    const char *slots = getenv("MOCK_VIDEO_ENCODE_SLOTS");
    if (encode && slots && atoi(slots) >= 2 && atoi(slots) <= MAX_SLOTS) caps->maxDpbSlots = (uint32_t)atoi(slots);
    caps->maxActiveReferencePictures = 16;
    const char *std = profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR ? VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_EXTENSION_NAME
                    : encode ? VK_STD_VULKAN_VIDEO_CODEC_H264_ENCODE_EXTENSION_NAME : VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_EXTENSION_NAME;
    snprintf(caps->stdHeaderVersion.extensionName, sizeof(caps->stdHeaderVersion.extensionName), "%s", std);
    caps->stdHeaderVersion.specVersion = VK_MAKE_VIDEO_STD_VERSION(1, 0, 0);
    bool codec = false;
    for (VkBaseOutStructure *s = caps->pNext; s; s = s->pNext) {
        switch (s->sType) {
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR:
            ((VkVideoDecodeCapabilitiesKHR *)s)->flags = decode_modes();
            break;
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR:
            ((VkVideoDecodeH264CapabilitiesKHR *)s)->maxLevelIdc = STD_VIDEO_H264_LEVEL_IDC_5_1;
            codec = true;
            break;
        case VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR:
            ((VkVideoDecodeH265CapabilitiesKHR *)s)->maxLevelIdc = STD_VIDEO_H265_LEVEL_IDC_5_1;
            codec = true;
            break;
        case VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR: {
            VkVideoEncodeCapabilitiesKHR *e = (VkVideoEncodeCapabilitiesKHR *)s;
            e->rateControlModes = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR | VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR |
                                  VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR;
            e->maxRateControlLayers = 1;
            e->maxBitrate = 100000000;
            e->maxQualityLevels = 1;
            e->encodeInputPictureGranularity = (VkExtent2D){16, 16};
            e->supportedEncodeFeedbackFlags = VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BUFFER_OFFSET_BIT_KHR |
                                              VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR;
            break;
        }
        case VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR: {
            VkVideoEncodeH264CapabilitiesKHR *h = (VkVideoEncodeH264CapabilitiesKHR *)s;
            h->maxLevelIdc = STD_VIDEO_H264_LEVEL_IDC_4_1;
            h->maxSliceCount = 1;
            h->maxPPictureL0ReferenceCount = 1;
            h->maxTemporalLayerCount = 1;
            h->minQp = 0;
            h->maxQp = 51;
            h->stdSyntaxFlags = 0; /* CAVLC only: every macroblock is I_PCM */
            codec = true;
            break;
        }
        default:
            break;
        }
    }
    if (!codec) mock_error("capabilities without the codec structure");
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mock_GetPhysicalDeviceVideoFormatPropertiesKHR(VkPhysicalDevice gpu, const VkPhysicalDeviceVideoFormatInfoKHR *info,
                                                                          uint32_t *count, VkVideoFormatPropertiesKHR *out)
{
    (void)gpu;
    const VkVideoProfileListInfoKHR *list = find_next(info->pNext, VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR);
    if (!list || list->profileCount != 1) { mock_error("format query without one profile"); return VK_ERROR_INITIALIZATION_FAILED; }
    const VkResult r = check_profile(list->pProfiles);
    if (r) return r;
    const bool encode = list->pProfiles->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
    const VkImageUsageFlags video = encode ? VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR
                                           : VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR;
    const VkImageUsageFlags allowed = video | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!(info->imageUsage & video) || (info->imageUsage & ~allowed)) return VK_ERROR_IMAGE_USAGE_NOT_SUPPORTED_KHR;
    if (!encode && (info->imageUsage & VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR) && (info->imageUsage & VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR) &&
        !(decode_modes() & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR))
        return VK_ERROR_IMAGE_USAGE_NOT_SUPPORTED_KHR;
    if (!out) { *count = 1; return VK_SUCCESS; }
    if (*count < 1) return VK_INCOMPLETE;
    *count = 1;
    out[0].format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    out[0].componentMapping = (VkComponentMapping){0};
    out[0].imageCreateFlags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    out[0].imageType = VK_IMAGE_TYPE_2D;
    out[0].imageTiling = VK_IMAGE_TILING_OPTIMAL;
    out[0].imageUsageFlags = allowed;
    return VK_SUCCESS;
}

/* ---- device ---------------------------------------------------------------------------- */

static VkResult VKAPI_CALL mock_CreateDevice(VkPhysicalDevice gpu, const VkDeviceCreateInfo *info, const VkAllocationCallbacks *a,
                                             VkDevice *out)
{
    (void)gpu; (void)a;
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
        bool known = false;
        for (uint32_t e = 0; e < extension_total(); ++e) known |= !strcmp(info->ppEnabledExtensionNames[i], device_extensions[e]);
        if (!known) return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    for (uint32_t i = 0; i < info->queueCreateInfoCount; ++i)
        if (info->pQueueCreateInfos[i].queueFamilyIndex >= family_total() || info->pQueueCreateInfos[i].queueCount != 1)
            mock_error("queue create info family=%u count=%u", info->pQueueCreateInfos[i].queueFamilyIndex,
                       info->pQueueCreateInfos[i].queueCount);
    const VkPhysicalDeviceVulkan13Features *f13 = find_next(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    if (!f13 || !f13->synchronization2) mock_error("synchronization2 not enabled");
    struct VkDevice_T *d = zalloc(sizeof(*d));
    d->loader.loaderMagic = ICD_LOADER_MAGIC;
    for (uint32_t i = 0; i < FAMILIES; ++i) d->queues[i] = (struct VkQueue_T){.loader = {ICD_LOADER_MAGIC}, .family = i};
    *out = d;
    return VK_SUCCESS;
}

static void VKAPI_CALL mock_DestroyDevice(VkDevice d, const VkAllocationCallbacks *a)
{
    (void)a;
    printf("MOCK_SUMMARY errors=%u\n", errors);
    free(d);
}

static void VKAPI_CALL mock_GetDeviceQueue(VkDevice d, uint32_t family, uint32_t index, VkQueue *out)
{
    if (family >= family_total() || index) mock_error("queue family=%u index=%u", family, index);
    *out = &d->queues[family < FAMILIES ? family : 0];
}

static VkResult VKAPI_CALL mock_DeviceWaitIdle(VkDevice d) { (void)d; return VK_SUCCESS; }

static VkResult VKAPI_CALL mock_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *a, VkDeviceMemory *out)
{
    (void)d; (void)a;
    if (info->memoryTypeIndex > 1) mock_error("memory type %u", info->memoryTypeIndex);
    struct VkDeviceMemory_T *m = zalloc(sizeof(*m));
    m->data = zalloc(info->allocationSize ? info->allocationSize : 1);
    m->size = info->allocationSize;
    m->type = info->memoryTypeIndex;
    *out = m;
    return m->data ? VK_SUCCESS : VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

static void VKAPI_CALL mock_FreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a)
{
    (void)d; (void)a;
    if (m) { free(m->data); free(m); }
}

static VkResult VKAPI_CALL mock_MapMemory(VkDevice d, VkDeviceMemory m, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void **out)
{
    (void)d; (void)size; (void)flags;
    if (m->type != 1) { mock_error("map of device-local memory"); return VK_ERROR_MEMORY_MAP_FAILED; }
    *out = m->data + offset;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mock_InvalidateMappedMemoryRanges(VkDevice d, uint32_t n, const VkMappedMemoryRange *r) { (void)d; (void)n; (void)r; return VK_SUCCESS; }

static VkResult VKAPI_CALL mock_CreateBuffer(VkDevice d, const VkBufferCreateInfo *info, const VkAllocationCallbacks *a, VkBuffer *out)
{
    (void)d; (void)a;
    struct VkBuffer_T *b = zalloc(sizeof(*b));
    b->size = info->size;
    b->usage = info->usage;
    b->video = info->usage & (VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR | VK_BUFFER_USAGE_VIDEO_ENCODE_DST_BIT_KHR);
    if (b->video && !find_next(info->pNext, VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR)) mock_error("video buffer without profile list");
    *out = b;
    return VK_SUCCESS;
}

static void VKAPI_CALL mock_DestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) { (void)d; (void)a; free(b); }

static void VKAPI_CALL mock_GetBufferMemoryRequirements(VkDevice d, VkBuffer b, VkMemoryRequirements *r)
{
    (void)d;
    *r = (VkMemoryRequirements){.size = (b->size + ALIGN - 1) / ALIGN * ALIGN, .alignment = ALIGN, .memoryTypeBits = 3};
}

static VkResult VKAPI_CALL mock_BindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize offset)
{
    (void)d;
    if (offset + b->size > m->size) mock_error("buffer outside its memory");
    b->memory = m;
    b->offset = offset;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mock_CreateImage(VkDevice d, const VkImageCreateInfo *info, const VkAllocationCallbacks *a, VkImage *out)
{
    (void)d; (void)a;
    if (info->format != VK_FORMAT_G8_B8R8_2PLANE_420_UNORM || info->arrayLayers > MAX_LAYERS || info->mipLevels != 1 ||
        info->extent.width % 2 || info->extent.height % 2) {
        mock_error("image format=%d layers=%u", info->format, info->arrayLayers);
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    if (info->sharingMode == VK_SHARING_MODE_CONCURRENT && info->queueFamilyIndexCount < 2) mock_error("concurrent image with one family");
    struct VkImage_T *im = zalloc(sizeof(*im));
    im->format = info->format;
    im->extent = info->extent;
    im->layers = info->arrayLayers;
    im->usage = info->usage;
    im->video_profile = find_next(info->pNext, VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR) != NULL;
    const VkImageUsageFlags video = VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR |
                                    VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR;
    if ((info->usage & video) && !im->video_profile) mock_error("video image without profile list");
    for (uint32_t i = 0; i < MAX_LAYERS; ++i) im->layout[i] = VK_IMAGE_LAYOUT_UNDEFINED;
    *out = im;
    return VK_SUCCESS;
}

static void VKAPI_CALL mock_DestroyImage(VkDevice d, VkImage im, const VkAllocationCallbacks *a) { (void)d; (void)a; free(im); }

static void VKAPI_CALL mock_GetImageMemoryRequirements(VkDevice d, VkImage im, VkMemoryRequirements *r)
{
    (void)d;
    const VkDeviceSize bytes = (VkDeviceSize)im->extent.width * im->extent.height * 3 / 2 * im->layers;
    *r = (VkMemoryRequirements){.size = (bytes + ALIGN - 1) / ALIGN * ALIGN, .alignment = ALIGN, .memoryTypeBits = 1};
}

static VkResult VKAPI_CALL mock_BindImageMemory(VkDevice d, VkImage im, VkDeviceMemory m, VkDeviceSize offset)
{
    (void)d;
    if (m->type != 0) mock_error("image bound to host memory");
    im->memory = m;
    im->offset = offset;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mock_CreateImageView(VkDevice d, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *a, VkImageView *out)
{
    (void)d; (void)a;
    struct VkImageView_T *v = zalloc(sizeof(*v));
    v->image = info->image;
    v->base = info->subresourceRange.baseArrayLayer;
    v->count = info->subresourceRange.layerCount == VK_REMAINING_ARRAY_LAYERS ? info->image->layers - v->base
                                                                              : info->subresourceRange.layerCount;
    v->type = info->viewType;
    const VkImageViewUsageCreateInfo *usage = find_next(info->pNext, VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO);
    v->usage = usage ? usage->usage : info->image->usage;
    if (v->usage & ~info->image->usage) mock_error("view usage beyond the image's");
    if (v->type != VK_IMAGE_VIEW_TYPE_2D && v->type != VK_IMAGE_VIEW_TYPE_2D_ARRAY) mock_error("view type %d", v->type);
    if (v->base + v->count > info->image->layers) mock_error("view layers beyond the image");
    *out = v;
    return VK_SUCCESS;
}

static void VKAPI_CALL mock_DestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) { (void)d; (void)a; free(v); }

static VkResult VKAPI_CALL mock_CreateCommandPool(VkDevice d, const VkCommandPoolCreateInfo *info, const VkAllocationCallbacks *a, VkCommandPool *out)
{
    (void)d; (void)a;
    struct VkCommandPool_T *p = zalloc(sizeof(*p));
    p->family = info->queueFamilyIndex;
    if (!(info->flags & VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT)) mock_error("pool without individual reset");
    *out = p;
    return VK_SUCCESS;
}

static void VKAPI_CALL mock_DestroyCommandPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a) { (void)d; (void)a; free(p); }

static VkResult VKAPI_CALL mock_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *out)
{
    (void)d;
    for (uint32_t i = 0; i < info->commandBufferCount; ++i) {
        struct VkCommandBuffer_T *c = zalloc(sizeof(*c));
        c->loader.loaderMagic = ICD_LOADER_MAGIC;
        c->family = info->commandPool->family;
        out[i] = c;
    }
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mock_ResetCommandBuffer(VkCommandBuffer c, VkCommandBufferResetFlags flags)
{
    (void)flags;
    c->count = 0;
    c->recording = c->in_scope = false;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mock_BeginCommandBuffer(VkCommandBuffer c, const VkCommandBufferBeginInfo *info)
{
    (void)info;
    if (c->recording) mock_error("begin of a recording command buffer");
    c->count = 0;
    c->recording = true;
    c->in_scope = false;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mock_EndCommandBuffer(VkCommandBuffer c)
{
    if (!c->recording || c->in_scope) mock_error("end of command buffer recording=%d in_scope=%d", c->recording, c->in_scope);
    c->recording = false;
    return VK_SUCCESS;
}

static MockCommand *record(VkCommandBuffer c, CommandKind kind)
{
    if (!c->recording) mock_error("command %d outside recording", kind);
    if (c->count == c->cap) {
        c->cap = c->cap ? 2 * c->cap : 16;
        c->commands = realloc(c->commands, c->cap * sizeof(MockCommand));
    }
    MockCommand *m = &c->commands[c->count++];
    memset(m, 0, sizeof(*m));
    m->kind = kind;
    return m;
}

static VkResult VKAPI_CALL mock_CreateFence(VkDevice d, const VkFenceCreateInfo *info, const VkAllocationCallbacks *a, VkFence *out)
{
    (void)d; (void)a;
    struct VkFence_T *f = zalloc(sizeof(*f));
    f->signaled = info->flags & VK_FENCE_CREATE_SIGNALED_BIT;
    *out = f;
    return VK_SUCCESS;
}

static void VKAPI_CALL mock_DestroyFence(VkDevice d, VkFence f, const VkAllocationCallbacks *a) { (void)d; (void)a; free(f); }

static VkResult VKAPI_CALL mock_WaitForFences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t timeout)
{
    (void)d; (void)all; (void)timeout;
    for (uint32_t i = 0; i < n; ++i) if (!f[i]->signaled) return VK_TIMEOUT;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mock_ResetFences(VkDevice d, uint32_t n, const VkFence *f)
{
    (void)d;
    for (uint32_t i = 0; i < n; ++i) f[i]->signaled = false;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mock_CreateSemaphore(VkDevice d, const VkSemaphoreCreateInfo *info, const VkAllocationCallbacks *a, VkSemaphore *out)
{
    (void)d; (void)a;
    *out = zalloc(sizeof(struct VkSemaphore_T));
    const VkSemaphoreTypeCreateInfo *type = find_next(info->pNext, VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
    (*out)->timeline = type && type->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE;
    return VK_SUCCESS;
}

static void VKAPI_CALL mock_DestroySemaphore(VkDevice d, VkSemaphore s, const VkAllocationCallbacks *a) { (void)d; (void)a; free(s); }

static VkResult VKAPI_CALL mock_CreateQueryPool(VkDevice d, const VkQueryPoolCreateInfo *info, const VkAllocationCallbacks *a, VkQueryPool *out)
{
    (void)d; (void)a;
    struct VkQueryPool_T *p = zalloc(sizeof(*p));
    p->type = info->queryType;
    p->count = info->queryCount;
    p->queries = zalloc(sizeof(MockQuery) * (info->queryCount ? info->queryCount : 1));
    if (p->type == VK_QUERY_TYPE_RESULT_STATUS_ONLY_KHR || p->type == VK_QUERY_TYPE_VIDEO_ENCODE_FEEDBACK_KHR) {
        const VkVideoProfileInfoKHR *profile = find_next(info->pNext, VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR);
        if (!profile || check_profile(profile)) mock_error("video query pool without a valid profile");
    }
    if (p->type == VK_QUERY_TYPE_VIDEO_ENCODE_FEEDBACK_KHR) {
        const VkQueryPoolVideoEncodeFeedbackCreateInfoKHR *f = find_next(info->pNext, VK_STRUCTURE_TYPE_QUERY_POOL_VIDEO_ENCODE_FEEDBACK_CREATE_INFO_KHR);
        if (!f) mock_error("feedback pool without its flags");
        p->feedback = f ? f->encodeFeedbackFlags : 0;
    }
    *out = p;
    return VK_SUCCESS;
}

static void VKAPI_CALL mock_DestroyQueryPool(VkDevice d, VkQueryPool p, const VkAllocationCallbacks *a)
{
    (void)d; (void)a;
    if (p) { free(p->queries); free(p); }
}

static VkResult VKAPI_CALL mock_GetQueryPoolResults(VkDevice d, VkQueryPool p, uint32_t first, uint32_t count, size_t size, void *data,
                                                    VkDeviceSize stride, VkQueryResultFlags flags)
{
    (void)d;
    const bool wide = flags & VK_QUERY_RESULT_64_BIT, status = flags & VK_QUERY_RESULT_WITH_STATUS_BIT_KHR;
    VkResult r = VK_SUCCESS;
    for (uint32_t i = 0; i < count; ++i) {
        const MockQuery *q = &p->queries[first + i];
        uint64_t values[4];
        unsigned n = 0;
        if (p->type == VK_QUERY_TYPE_VIDEO_ENCODE_FEEDBACK_KHR) {
            if (p->feedback & VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BUFFER_OFFSET_BIT_KHR) values[n++] = q->offset;
            if (p->feedback & VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR) values[n++] = q->bytes;
        }
        if (status) values[n++] = (uint64_t)q->status;
        if (!status && p->type == VK_QUERY_TYPE_RESULT_STATUS_ONLY_KHR) mock_error("status query read without WITH_STATUS");
        if ((size_t)(i * stride) + n * (wide ? 8 : 4) > size) { mock_error("query results beyond dataSize"); return VK_ERROR_UNKNOWN; }
        if (!q->available) { r = VK_NOT_READY; continue; }
        uint8_t *at = (uint8_t *)data + i * stride;
        for (unsigned v = 0; v < n; ++v) {
            if (wide) memcpy(at + 8 * v, &values[v], 8);
            else { const uint32_t narrow = (uint32_t)values[v]; memcpy(at + 4 * v, &narrow, 4); }
        }
    }
    return r;
}

static VkResult VKAPI_CALL mock_CreateVideoSessionKHR(VkDevice d, const VkVideoSessionCreateInfoKHR *info, const VkAllocationCallbacks *a,
                                                      VkVideoSessionKHR *out)
{
    (void)d; (void)a;
    const VkResult r = check_profile(info->pVideoProfile);
    if (r) return r;
    const bool encode = info->pVideoProfile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
    if (info->queueFamilyIndex != (encode ? FAMILY_ENCODE : FAMILY_DECODE)) mock_error("session on family %u", info->queueFamilyIndex);
    if (info->maxDpbSlots > MAX_SLOTS || info->maxActiveReferencePictures > 16 || !info->pStdHeaderVersion ||
        info->pictureFormat != VK_FORMAT_G8_B8R8_2PLANE_420_UNORM || info->referencePictureFormat != VK_FORMAT_G8_B8R8_2PLANE_420_UNORM)
        mock_error("session parameters slots=%u refs=%u", info->maxDpbSlots, info->maxActiveReferencePictures);
    struct VkVideoSessionKHR_T *s = zalloc(sizeof(*s));
    s->op = info->pVideoProfile->videoCodecOperation;
    s->family = info->queueFamilyIndex;
    s->max_slots = info->maxDpbSlots;
    s->max_refs = info->maxActiveReferencePictures;
    s->extent = info->maxCodedExtent;
    s->rate_control = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR;
    *out = s;
    return VK_SUCCESS;
}

static void VKAPI_CALL mock_DestroyVideoSessionKHR(VkDevice d, VkVideoSessionKHR s, const VkAllocationCallbacks *a) { (void)d; (void)a; free(s); }

static VkResult VKAPI_CALL mock_GetVideoSessionMemoryRequirementsKHR(VkDevice d, VkVideoSessionKHR s, uint32_t *count,
                                                                     VkVideoSessionMemoryRequirementsKHR *out)
{
    (void)d; (void)s;
    if (!out) { *count = 2; return VK_SUCCESS; }
    const uint32_t n = *count < 2 ? *count : 2;
    for (uint32_t i = 0; i < n; ++i) {
        if (out[i].sType != VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR) mock_error("memory requirements sType");
        out[i].memoryBindIndex = 7 + i;
        out[i].memoryRequirements = (VkMemoryRequirements){.size = 65536 * (i + 1), .alignment = ALIGN, .memoryTypeBits = i ? 3 : 1};
    }
    *count = n;
    return n < 2 ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult VKAPI_CALL mock_BindVideoSessionMemoryKHR(VkDevice d, VkVideoSessionKHR s, uint32_t n, const VkBindVideoSessionMemoryInfoKHR *b)
{
    (void)d;
    unsigned seen = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (b[i].memoryBindIndex != 7 && b[i].memoryBindIndex != 8) mock_error("bind index %u", b[i].memoryBindIndex);
        else seen |= 1u << (b[i].memoryBindIndex - 7);
        if (b[i].memorySize < 65536u * (b[i].memoryBindIndex - 6)) mock_error("session memory too small");
    }
    s->bound_memory = seen == 3;
    if (!s->bound_memory) mock_error("session memory not fully bound");
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mock_CreateVideoSessionParametersKHR(VkDevice d, const VkVideoSessionParametersCreateInfoKHR *info,
                                                                const VkAllocationCallbacks *a, VkVideoSessionParametersKHR *out)
{
    (void)d; (void)a;
    struct VkVideoSessionParametersKHR_T *p = zalloc(sizeof(*p));
    p->session = info->videoSession;
    if (p->session->op == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
        const VkVideoDecodeH264SessionParametersCreateInfoKHR *h = find_next(info->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR);
        if (h && h->pParametersAddInfo) {
            if ((p->has_sps = h->pParametersAddInfo->stdSPSCount > 0)) p->sps = h->pParametersAddInfo->pStdSPSs[0];
            if ((p->has_pps = h->pParametersAddInfo->stdPPSCount > 0)) p->pps = h->pParametersAddInfo->pStdPPSs[0];
        }
    } else {
        const VkVideoEncodeH264SessionParametersCreateInfoKHR *h = find_next(info->pNext, VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR);
        if (h && h->pParametersAddInfo) {
            if ((p->has_sps = h->pParametersAddInfo->stdSPSCount > 0)) p->sps = h->pParametersAddInfo->pStdSPSs[0];
            if ((p->has_pps = h->pParametersAddInfo->stdPPSCount > 0)) p->pps = h->pParametersAddInfo->pStdPPSs[0];
        }
    }
    if (!p->has_sps || !p->has_pps) mock_error("session parameters without SPS and PPS");
    if (!p->sps.pSequenceParameterSetVui != !p->sps.flags.vui_parameters_present_flag) mock_error("VUI and its flag differ");
    p->sps.flags.vui_parameters_present_flag = 0; /* taken, not written */
    p->sps.pSequenceParameterSetVui = NULL;
    p->sps.pScalingLists = NULL;
    p->sps.pOffsetForRefFrame = NULL;
    p->pps.pScalingLists = NULL;
    *out = p;
    return VK_SUCCESS;
}

static void VKAPI_CALL mock_DestroyVideoSessionParametersKHR(VkDevice d, VkVideoSessionParametersKHR p, const VkAllocationCallbacks *a)
{
    (void)d; (void)a;
    free(p);
}

static VkResult VKAPI_CALL mock_GetEncodedVideoSessionParametersKHR(VkDevice d, const VkVideoEncodeSessionParametersGetInfoKHR *info,
                                                                    VkVideoEncodeSessionParametersFeedbackInfoKHR *feedback,
                                                                    size_t *size, void *data)
{
    (void)d;
    const VkVideoEncodeH264SessionParametersGetInfoKHR *h = find_next(info->pNext, VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_GET_INFO_KHR);
    const VkVideoSessionParametersKHR p = info->videoSessionParameters;
    if (!h || (!h->writeStdSPS && !h->writeStdPPS)) { mock_error("get encoded parameters without H.264 info"); return VK_ERROR_UNKNOWN; }
    uint8_t out[512], rbsp[128];
    size_t n = 0;
    H264Sps sps;
    H264Pps pps;
    video_from_std_sps(&p->sps, &sps);
    video_from_std_pps(&p->pps, &pps);
    if (h->writeStdSPS) {
        const size_t r = h264_write_sps(&sps, rbsp, sizeof(rbsp));
        n += h264_nal_wrap(out + n, sizeof(out) - n, 3, 7, rbsp, r);
    }
    if (h->writeStdPPS) {
        const size_t r = h264_write_pps(&pps, rbsp, sizeof(rbsp));
        n += h264_nal_wrap(out + n, sizeof(out) - n, 3, 8, rbsp, r);
    }
    if (feedback) {
        feedback->hasOverrides = VK_FALSE;
        VkVideoEncodeH264SessionParametersFeedbackInfoKHR *f = (void *)find_next(feedback->pNext,
            VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_FEEDBACK_INFO_KHR);
        if (f) f->hasStdSPSOverrides = f->hasStdPPSOverrides = VK_FALSE;
    }
    if (!data) { *size = n; return VK_SUCCESS; }
    if (*size < n) { *size = 0; return VK_INCOMPLETE; }
    memcpy(data, out, n);
    *size = n;
    return VK_SUCCESS;
}

/* ---- recording ----------------------------------------------------------------------------- */

static void VKAPI_CALL mock_CmdPipelineBarrier2(VkCommandBuffer c, const VkDependencyInfo *info)
{
    for (uint32_t i = 0; i < info->imageMemoryBarrierCount; ++i) {
        const VkImageMemoryBarrier2 *b = &info->pImageMemoryBarriers[i];
        MockCommand *m = record(c, C_BARRIER);
        m->image = b->image;
        m->base = b->subresourceRange.baseArrayLayer;
        m->count = b->subresourceRange.layerCount;
        m->from = b->oldLayout;
        m->to = b->newLayout;
        const VkPipelineStageFlags2 video = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR | VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR;
        if (c->family == FAMILY_GRAPHICS && ((b->srcStageMask | b->dstStageMask) & video)) mock_error("video stage on the graphics queue");
        if (c->family != FAMILY_GRAPHICS && ((b->srcStageMask | b->dstStageMask) & VK_PIPELINE_STAGE_2_COPY_BIT)) mock_error("copy stage on a video queue");
    }
    for (uint32_t i = 0; i < info->memoryBarrierCount; ++i) {
        const VkMemoryBarrier2 *b = &info->pMemoryBarriers[i];
        const VkPipelineStageFlags2 stages = b->srcStageMask | b->dstStageMask;
        if (c->family == FAMILY_DECODE && (stages & VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR)) mock_error("encode stage on the decode queue");
        if (c->family == FAMILY_ENCODE && (stages & VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR)) mock_error("decode stage on the encode queue");
    }
}

static void copy_command(VkCommandBuffer c, CommandKind kind, VkBuffer buffer, VkImage image, VkImageLayout layout, uint32_t n,
                         const VkBufferImageCopy *regions)
{
    if (c->family != FAMILY_GRAPHICS) mock_error("copy on family %u", c->family);
    if (c->in_scope) mock_error("copy inside a video coding scope");
    MockCommand *m = record(c, kind);
    m->buffer = buffer;
    m->image = image;
    m->layout = layout;
    m->region_count = n < 32 ? n : 32;
    memcpy(m->regions, regions, m->region_count * sizeof(*regions));
}

static void VKAPI_CALL mock_CmdCopyBufferToImage(VkCommandBuffer c, VkBuffer b, VkImage im, VkImageLayout l, uint32_t n, const VkBufferImageCopy *r)
{
    copy_command(c, C_COPY_B2I, b, im, l, n, r);
}

static void VKAPI_CALL mock_CmdCopyImageToBuffer(VkCommandBuffer c, VkImage im, VkImageLayout l, VkBuffer b, uint32_t n, const VkBufferImageCopy *r)
{
    copy_command(c, C_COPY_I2B, b, im, l, n, r);
}

static void VKAPI_CALL mock_CmdResetQueryPool(VkCommandBuffer c, VkQueryPool p, uint32_t first, uint32_t count)
{
    if (c->in_scope) mock_error("query reset inside a video coding scope");
    for (uint32_t i = 0; i < count; ++i) {
        MockCommand *m = record(c, C_RESET_QUERY);
        m->pool = p;
        m->query = first + i;
    }
}

static void VKAPI_CALL mock_CmdBeginQuery(VkCommandBuffer c, VkQueryPool p, uint32_t query, VkQueryControlFlags flags)
{
    (void)flags;
    if (!c->in_scope) mock_error("video query outside a coding scope");
    MockCommand *m = record(c, C_BEGIN_QUERY);
    m->pool = p;
    m->query = query;
}

static void VKAPI_CALL mock_CmdEndQuery(VkCommandBuffer c, VkQueryPool p, uint32_t query)
{
    MockCommand *m = record(c, C_END_QUERY);
    m->pool = p;
    m->query = query;
}

static MockPicture picture_of(const VkVideoPictureResourceInfoKHR *r, int32_t slot)
{
    MockPicture p = {.slot = slot};
    if (!r || r->sType != VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR || !r->imageViewBinding) {
        mock_error("picture resource missing");
        return p;
    }
    p.view = r->imageViewBinding;
    p.layer = r->imageViewBinding->base + r->baseArrayLayer;
    if (r->baseArrayLayer >= r->imageViewBinding->count) mock_error("baseArrayLayer %u beyond the view", r->baseArrayLayer);
    if (r->codedOffset.x || r->codedOffset.y) mock_error("coded offset");
    return p;
}

static MockPicture slot_picture(const VkVideoReferenceSlotInfoKHR *s, bool encode)
{
    if (s->sType != VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR) mock_error("reference slot sType");
    MockPicture p = picture_of(s->pPictureResource, s->slotIndex);
    if (encode) {
        const VkVideoEncodeH264DpbSlotInfoKHR *i = find_next(s->pNext, VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR);
        if ((p.has_info = i && i->pStdReferenceInfo)) p.encode = *i->pStdReferenceInfo;
    } else {
        const VkVideoDecodeH264DpbSlotInfoKHR *i = find_next(s->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR);
        if ((p.has_info = i && i->pStdReferenceInfo)) p.decode = *i->pStdReferenceInfo;
    }
    return p;
}

static void VKAPI_CALL mock_CmdBeginVideoCodingKHR(VkCommandBuffer c, const VkVideoBeginCodingInfoKHR *info)
{
    if (c->in_scope) mock_error("nested video coding scope");
    if (c->family == FAMILY_GRAPHICS) mock_error("video coding on the graphics queue");
    c->in_scope = true;
    MockCommand *m = record(c, C_BEGIN_CODING);
    m->session = info->videoSession;
    m->parameters = info->videoSessionParameters;
    if (info->videoSession->family != c->family) mock_error("session of family %u on family %u", info->videoSession->family, c->family);
    m->bound_count = info->referenceSlotCount < MAX_BOUND ? info->referenceSlotCount : MAX_BOUND;
    for (uint32_t i = 0; i < m->bound_count; ++i)
        m->bound[i] = slot_picture(&info->pReferenceSlots[i], info->videoSession->op == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR);
    const VkVideoEncodeRateControlInfoKHR *rc = find_next(info->pNext, VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR);
    m->has_rate_control = rc != NULL;
    m->rate_control = rc ? rc->rateControlMode : VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR;
}

static void VKAPI_CALL mock_CmdControlVideoCodingKHR(VkCommandBuffer c, const VkVideoCodingControlInfoKHR *info)
{
    if (!c->in_scope) mock_error("control outside a coding scope");
    MockCommand *m = record(c, C_CONTROL);
    m->control = info->flags;
    const VkVideoEncodeRateControlInfoKHR *rc = find_next(info->pNext, VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR);
    if ((info->flags & VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR) && !rc) mock_error("rate control flag without its structure");
    m->has_rate_control = rc != NULL;
    m->rate_control = rc ? rc->rateControlMode : VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR;
}

static void VKAPI_CALL mock_CmdEndVideoCodingKHR(VkCommandBuffer c, const VkVideoEndCodingInfoKHR *info)
{
    (void)info;
    if (!c->in_scope) mock_error("end without a coding scope");
    c->in_scope = false;
    record(c, C_END_CODING);
}

static void VKAPI_CALL mock_CmdDecodeVideoKHR(VkCommandBuffer c, const VkVideoDecodeInfoKHR *info)
{
    if (!c->in_scope || c->family != FAMILY_DECODE) mock_error("decode outside a decode scope");
    MockCommand *m = record(c, C_DECODE);
    m->buffer = info->srcBuffer;
    m->offset = info->srcBufferOffset;
    m->range = info->srcBufferRange;
    m->target = picture_of(&info->dstPictureResource, -1);
    if ((m->has_setup = info->pSetupReferenceSlot != NULL)) m->setup = slot_picture(info->pSetupReferenceSlot, false);
    m->ref_count = info->referenceSlotCount;
    if (m->ref_count > 16) { mock_error("more references than the mock keeps"); m->ref_count = 16; }
    for (uint32_t i = 0; i < m->ref_count; ++i) m->refs[i] = slot_picture(&info->pReferenceSlots[i], false);
    const VkVideoDecodeH264PictureInfoKHR *h = find_next(info->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR);
    if (!h || !h->pStdPictureInfo || !h->sliceCount || h->sliceCount > 8) { mock_error("decode without H.264 picture info"); return; }
    m->decode_info = *h->pStdPictureInfo;
    m->slices = h->sliceCount;
    memcpy(m->slice_offsets, h->pSliceOffsets, h->sliceCount * sizeof(uint32_t));
}

static void VKAPI_CALL mock_CmdEncodeVideoKHR(VkCommandBuffer c, const VkVideoEncodeInfoKHR *info)
{
    if (!c->in_scope || c->family != FAMILY_ENCODE) mock_error("encode outside an encode scope");
    MockCommand *m = record(c, C_ENCODE);
    m->buffer = info->dstBuffer;
    m->offset = info->dstBufferOffset;
    m->range = info->dstBufferRange;
    m->target = picture_of(&info->srcPictureResource, -1);
    if ((m->has_setup = info->pSetupReferenceSlot != NULL)) m->setup = slot_picture(info->pSetupReferenceSlot, true);
    m->ref_count = info->referenceSlotCount;
    if (m->ref_count > 16) { mock_error("more references than the mock keeps"); m->ref_count = 16; }
    for (uint32_t i = 0; i < m->ref_count; ++i) m->refs[i] = slot_picture(&info->pReferenceSlots[i], true);
    if (info->precedingExternallyEncodedBytes) mock_error("precedingExternallyEncodedBytes");
    const VkVideoEncodeH264PictureInfoKHR *h = find_next(info->pNext, VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR);
    if (!h || !h->pStdPictureInfo || h->naluSliceEntryCount != 1 || !h->pNaluSliceEntries ||
        !h->pNaluSliceEntries[0].pStdSliceHeader) { mock_error("encode without one H.264 slice"); return; }
    m->encode_info = *h->pStdPictureInfo;
    if ((m->has_lists = h->pStdPictureInfo->pRefLists != NULL)) m->lists = *h->pStdPictureInfo->pRefLists;
    m->encode_info.pRefLists = NULL;
    m->slice_header = *h->pNaluSliceEntries[0].pStdSliceHeader;
    m->slice_header.pWeightTable = NULL;
    m->qp = h->pNaluSliceEntries[0].constantQp;
    m->slice_entries = h->naluSliceEntryCount;
    if (h->generatePrefixNalu) mock_error("prefix NAL unit");
}

/* ---- execution ------------------------------------------------------------------------------- */

typedef struct { VkVideoSessionKHR session; VkVideoSessionParametersKHR parameters; MockPicture bound[MAX_BOUND]; uint32_t bound_count;
                 VkQueryPool pool; uint32_t query; bool query_active; } Scope;

static bool same_picture(const MockPicture *a, const MockPicture *b) { return a->view && b->view && a->view->image == b->view->image && a->layer == b->layer; }

static VkImageLayout layout_of(const MockPicture *p) { return p->view ? p->view->image->layout[p->layer] : VK_IMAGE_LAYOUT_UNDEFINED; }

static bool bound_in(const Scope *s, const MockPicture *p, int32_t slot)
{
    for (uint32_t i = 0; i < s->bound_count; ++i)
        if (same_picture(&s->bound[i], p) && s->bound[i].slot == slot) return true;
    return false;
}

static void finish_query(Scope *s, int64_t status, uint64_t offset, uint64_t bytes)
{
    if (!s->query_active) return;
    MockQuery *q = &s->pool->queries[s->query];
    q->status = status;
    q->offset = offset;
    q->bytes = bytes;
}

/* True when another active slot holds the same picture numbers as the one set up in slot. */
static bool duplicate_slot(VkVideoSessionKHR session, uint32_t slot)
{
    const MockSlot *set = &session->slots[slot];
    for (uint32_t i = 0; i < session->max_slots; ++i)
        if (i != slot && session->slots[i].active && session->slots[i].frame_num == set->frame_num && session->slots[i].poc == set->poc) {
            mock_error("active DPB slots %u and %u both hold frame_num=%u poc=%d", i, slot, set->frame_num, set->poc);
            return true;
        }
    return false;
}

#define FAIL_QUERY(s) do { finish_query(s, VK_QUERY_RESULT_STATUS_ERROR_KHR, 0, 0); return; } while (0)

static void execute_decode(Scope *s, const MockCommand *m)
{
    VkVideoSessionKHR session = s->session;
    int64_t status = VK_QUERY_RESULT_STATUS_COMPLETE_KHR;
    const char *why = NULL;
    if (!session->reset) { mock_error("decode before the session reset"); status = VK_QUERY_RESULT_STATUS_ERROR_KHR; }
    if (!s->parameters) { mock_error("decode without session parameters"); FAIL_QUERY(s); }
    if (m->offset % ALIGN || m->range % ALIGN || m->offset + m->range > m->buffer->size) mock_error("bitstream range %llu+%llu", (unsigned long long)m->offset, (unsigned long long)m->range);
    if (!m->has_setup || m->setup.slot < 0 || (uint32_t)m->setup.slot >= session->max_slots || !m->setup.has_info) {
        mock_error("decode without a valid setup slot");
        FAIL_QUERY(s);
    }
    if (!bound_in(s, &m->setup, -1) && !bound_in(s, &m->setup, m->setup.slot)) mock_error("setup picture not bound by begin");
    const bool coincide = same_picture(&m->target, &m->setup);
    if (coincide && !(decode_modes() & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR)) mock_error("coincide output not offered");
    if (!coincide && !(decode_modes() & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR)) mock_error("distinct output not offered");
    if (layout_of(&m->target) != (coincide ? VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR : VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR))
        mock_error("decode output layout %d", layout_of(&m->target));
    if (layout_of(&m->setup) != VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR) mock_error("setup layout %d", layout_of(&m->setup));
    const uint8_t *reference = NULL;
    for (uint32_t i = 0; i < m->ref_count; ++i) {
        const MockPicture *r = &m->refs[i];
        if (r->slot < 0 || (uint32_t)r->slot >= session->max_slots || !session->slots[r->slot].active) { mock_error("reference slot %d not active", r->slot); continue; }
        const MockSlot *slot = &session->slots[r->slot];
        if (!bound_in(s, r, r->slot)) mock_error("reference slot %d not bound by begin", r->slot);
        if (slot->image != r->view->image || slot->layer != r->layer) mock_error("reference slot %d with another picture", r->slot);
        if (layout_of(r) != VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR) mock_error("reference layout %d", layout_of(r));
        if (!r->has_info || r->decode.FrameNum != slot->frame_num || r->decode.PicOrderCnt[0] != slot->poc)
            mock_error("reference slot %d info frame_num=%u poc=%d, set up as %u/%d", r->slot, r->decode.FrameNum,
                       r->decode.PicOrderCnt[0], slot->frame_num, slot->poc);
        if (r->decode.flags.top_field_flag || r->decode.flags.bottom_field_flag) mock_error("field flags on a progressive reference");
        reference = image_layer(slot->image, slot->layer);
    }
    if (m->slices != 1) { mock_error("the mock decodes one slice per picture"); FAIL_QUERY(s); }
    const uint8_t *data = m->buffer->memory->data + m->buffer->offset + m->offset + m->slice_offsets[0];
    size_t size = m->range - m->slice_offsets[0];
    size_t skip = data[0] == 0 && data[1] == 0 && data[2] == 1 ? 3 : data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1 ? 4 : 0;
    if (!skip) { mock_error("slice without a start code"); FAIL_QUERY(s); }
    data += skip;
    size -= skip;
    while (size && data[size - 1] == 0) --size;
    H264Sps sps;
    H264Pps pps;
    video_from_std_sps(&s->parameters->sps, &sps);
    video_from_std_pps(&s->parameters->pps, &pps);
    uint8_t *output = image_layer(m->target.view->image, m->target.layer);
    H264SliceHeader h;
    if (!h264_pcm_decode(data, size, &sps, &pps, reference, output, &h, &why)) {
        mock_error("decode: %s", why ? why : "?");
        FAIL_QUERY(s);
    }
    const StdVideoDecodeH264PictureInfo *p = &m->decode_info;
    const int32_t poc = h264_poc(&session->poc, &sps, &h);
    if (p->frame_num != h.frame_num || p->flags.IdrPicFlag != h264_slice_is_idr(&h) || (h264_slice_is_idr(&h) && p->idr_pic_id != h.idr_pic_id) ||
        p->flags.is_reference != (h.ref_idc != 0) || p->PicOrderCnt[0] != poc || p->flags.field_pic_flag ||
        p->seq_parameter_set_id != sps.sps_id || p->pic_parameter_set_id != pps.pps_id)
        mock_error("picture info frame_num=%u idr=%d idr_pic_id=%u ref=%d poc=%d, slice says %u/%d/%u/%u/%d", p->frame_num,
                   p->flags.IdrPicFlag, p->idr_pic_id, p->flags.is_reference, p->PicOrderCnt[0], h.frame_num,
                   h264_slice_is_idr(&h), h.idr_pic_id, h.ref_idc, poc);
    if (h264_slice_kind(&h) == 0 && !m->ref_count) mock_error("P picture without references");
    /* The reference set of the sliding window (8.2.5.3), cleared by an IDR. */
    if (h264_slice_is_idr(&h)) session->ref_count = 0;
    bool same = m->ref_count == session->ref_count;
    for (uint32_t i = 0; same && i < m->ref_count; ++i) {
        bool found = false;
        for (unsigned r = 0; r < session->ref_count; ++r)
            found |= m->refs[i].decode.FrameNum == session->ref_frame_num[r] && m->refs[i].decode.PicOrderCnt[0] == session->ref_poc[r];
        same = found;
    }
    if (!same) mock_error("decode references (%u) are not the H.264 reference set (%u)", m->ref_count, session->ref_count);
    if (h.ref_idc) {
        const unsigned window = sps.max_num_ref_frames ? sps.max_num_ref_frames : 1;
        if (session->ref_count == window) {
            memmove(session->ref_frame_num, session->ref_frame_num + 1, (window - 1) * sizeof(uint16_t));
            memmove(session->ref_poc, session->ref_poc + 1, (window - 1) * sizeof(int32_t));
            --session->ref_count;
        }
        session->ref_frame_num[session->ref_count] = (uint16_t)h.frame_num;
        session->ref_poc[session->ref_count++] = poc;
    }
    if (!coincide) memcpy(image_layer(m->setup.view->image, m->setup.layer), output,
                          (size_t)m->target.view->image->extent.width * m->target.view->image->extent.height * 3 / 2);
    if (m->setup.decode.FrameNum != p->frame_num || m->setup.decode.PicOrderCnt[0] != p->PicOrderCnt[0])
        mock_error("setup slot info differs from the picture info");
    session->slots[m->setup.slot] = (MockSlot){.active = true, .image = m->setup.view->image, .layer = m->setup.layer,
                                               .frame_num = m->setup.decode.FrameNum, .poc = m->setup.decode.PicOrderCnt[0]};
    /* An IDR empties the DPB, so it is judged from the next picture on, as NVIDIA does. */
    if (!h264_slice_is_idr(&h) && duplicate_slot(session, (uint32_t)m->setup.slot)) FAIL_QUERY(s);
    finish_query(s, status, 0, 0);
}

static void execute_encode(Scope *s, const MockCommand *m)
{
    VkVideoSessionKHR session = s->session;
    if (!session->reset) mock_error("encode before the session reset");
    if (!s->parameters) { mock_error("encode without session parameters"); FAIL_QUERY(s); }
    if (m->offset % ALIGN || m->offset + m->range > m->buffer->size) mock_error("bitstream range");
    if (layout_of(&m->target) != VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR) mock_error("encode source layout %d", layout_of(&m->target));
    if (!m->has_setup || m->setup.slot < 0 || (uint32_t)m->setup.slot >= session->max_slots || !m->setup.has_info) {
        mock_error("encode without a valid setup slot");
        FAIL_QUERY(s);
    }
    if (!bound_in(s, &m->setup, -1) && !bound_in(s, &m->setup, m->setup.slot)) mock_error("setup picture not bound by begin");
    if (layout_of(&m->setup) != VK_IMAGE_LAYOUT_VIDEO_ENCODE_DPB_KHR) mock_error("encode setup layout %d", layout_of(&m->setup));
    const StdVideoEncodeH264PictureInfo *p = &m->encode_info;
    const bool idr = p->flags.IdrPicFlag, intra = m->slice_header.slice_type == STD_VIDEO_H264_SLICE_TYPE_I;
    if (idr != (p->primary_pic_type == STD_VIDEO_H264_PICTURE_TYPE_IDR)) mock_error("IdrPicFlag and primary_pic_type differ");
    if (!intra && (m->ref_count != 1 || !m->has_lists || m->lists.RefPicList0[0] != (uint8_t)m->refs[0].slot ||
                   m->lists.num_ref_idx_l0_active_minus1 != 0))
        mock_error("P picture references: count=%u list0=%u", m->ref_count, m->has_lists ? m->lists.RefPicList0[0] : 255);
    for (uint32_t i = 0; i < m->ref_count; ++i) {
        const MockPicture *r = &m->refs[i];
        if (r->slot < 0 || (uint32_t)r->slot >= session->max_slots || !session->slots[r->slot].active) { mock_error("reference slot %d not active", r->slot); continue; }
        const MockSlot *slot = &session->slots[r->slot];
        if (!bound_in(s, r, r->slot)) mock_error("reference slot %d not bound by begin", r->slot);
        if (slot->image != r->view->image || slot->layer != r->layer) mock_error("reference slot %d with another picture", r->slot);
        if (!r->has_info || r->encode.FrameNum != slot->frame_num || r->encode.PicOrderCnt != slot->poc) mock_error("reference info");
    }
    if (session->rate_control == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR ? m->qp < 0 || m->qp > 51 : m->qp != 0)
        mock_error("constantQp %d with rate control %d", m->qp, session->rate_control);
    H264Sps sps;
    H264Pps pps;
    video_from_std_sps(&s->parameters->sps, &sps);
    video_from_std_pps(&s->parameters->pps, &pps);
    if (pps.entropy_coding_mode) { mock_error("the mock writes CAVLC only"); pps.entropy_coding_mode = false; }
    const int32_t qp = session->rate_control == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR ? m->qp : 26;
    const H264SliceHeader h = {.nal_type = idr ? 5 : 1, .ref_idc = p->flags.is_reference ? 2 : 0, .slice_type = intra ? 7 : 5,
        .frame_num = p->frame_num & ((1u << (sps.log2_max_frame_num_minus4 + 4)) - 1), .idr_pic_id = p->idr_pic_id,
        .poc_lsb = (uint32_t)p->PicOrderCnt & ((1u << (sps.log2_max_poc_lsb_minus4 + 4)) - 1),
        .slice_qp_delta = qp - (26 + pps.pic_init_qp_minus26), .disable_deblocking = m->slice_header.disable_deblocking_filter_idc,
        .alpha_div2 = m->slice_header.slice_alpha_c0_offset_div2, .beta_div2 = m->slice_header.slice_beta_offset_div2};
    const uint8_t *source = image_layer(m->target.view->image, m->target.layer);
    uint8_t *out = m->buffer->memory->data + m->buffer->offset + m->offset;
    const size_t bytes = h264_pcm_slice(out, m->range, &sps, &pps, &h, source, NULL);
    if (!bytes) { mock_error("encode output does not fit"); FAIL_QUERY(s); }
    memcpy(image_layer(m->setup.view->image, m->setup.layer), source,
           (size_t)m->target.view->image->extent.width * m->target.view->image->extent.height * 3 / 2);
    session->slots[m->setup.slot] = (MockSlot){.active = true, .image = m->setup.view->image, .layer = m->setup.layer,
                                               .frame_num = (uint16_t)m->setup.encode.FrameNum, .poc = m->setup.encode.PicOrderCnt};
    if (!idr && duplicate_slot(session, (uint32_t)m->setup.slot)) FAIL_QUERY(s);
    finish_query(s, VK_QUERY_RESULT_STATUS_COMPLETE_KHR, 0, bytes);
}

static void execute_copy(const MockCommand *m)
{
    VkImage im = m->image;
    for (uint32_t i = 0; i < m->region_count; ++i) {
        const VkBufferImageCopy *r = &m->regions[i];
        const uint32_t layer = r->imageSubresource.baseArrayLayer, plane = r->imageSubresource.aspectMask == VK_IMAGE_ASPECT_PLANE_1_BIT;
        const VkImageLayout want = m->kind == C_COPY_B2I ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        if (r->imageSubresource.layerCount != 1 || layer >= im->layers || m->layout != want || im->layout[layer] != want)
            mock_error("copy layer=%u layout=%d/%d", layer, m->layout, layer < im->layers ? im->layout[layer] : -1);
        if (r->imageSubresource.aspectMask != VK_IMAGE_ASPECT_PLANE_0_BIT && !plane) mock_error("copy aspect 0x%x", r->imageSubresource.aspectMask);
        const uint32_t width = r->imageExtent.width, height = r->imageExtent.height, texel = plane ? 2 : 1;
        const uint32_t plane_width = im->extent.width / (plane ? 2 : 1), plane_height = im->extent.height / (plane ? 2 : 1);
        if (r->imageOffset.x || r->imageOffset.y || width != plane_width || height != plane_height) mock_error("copy extent %ux%u", width, height);
        const uint32_t row = (r->bufferRowLength ? r->bufferRowLength : width) * texel;
        uint8_t *buffer = m->buffer->memory->data + m->buffer->offset + r->bufferOffset;
        uint8_t *image = image_layer(im, layer) + (plane ? (size_t)im->extent.width * im->extent.height : 0);
        if (r->bufferOffset + (size_t)row * height > m->buffer->size) { mock_error("copy beyond the buffer"); continue; }
        for (uint32_t y = 0; y < height; ++y) {
            if (m->kind == C_COPY_B2I) memcpy(image + (size_t)y * im->extent.width, buffer + (size_t)y * row, (size_t)width * texel);
            else memcpy(buffer + (size_t)y * row, image + (size_t)y * im->extent.width, (size_t)width * texel);
        }
    }
}

static void execute(VkQueue queue, VkCommandBuffer c)
{
    if (c->family != queue->family) mock_error("command buffer of family %u on queue family %u", c->family, queue->family);
    if (c->recording) mock_error("submit of a recording command buffer");
    Scope scope = {0};
    for (size_t i = 0; i < c->count; ++i) {
        const MockCommand *m = &c->commands[i];
        switch (m->kind) {
        case C_BARRIER:
            for (uint32_t l = m->base; l < m->base + m->count && l < m->image->layers; ++l) {
                if (m->from != VK_IMAGE_LAYOUT_UNDEFINED && m->image->layout[l] != m->from)
                    mock_error("barrier from layout %d, layer %u is in %d", m->from, l, m->image->layout[l]);
                m->image->layout[l] = m->to;
            }
            break;
        case C_COPY_B2I: case C_COPY_I2B: execute_copy(m); break;
        case C_RESET_QUERY: m->pool->queries[m->query] = (MockQuery){.reset = true}; break;
        case C_BEGIN_QUERY:
            if (!m->pool->queries[m->query].reset) mock_error("query %u begun without a reset", m->query);
            scope.pool = m->pool;
            scope.query = m->query;
            scope.query_active = true;
            m->pool->queries[m->query].active = true;
            break;
        case C_END_QUERY:
            if (!scope.query_active || scope.query != m->query) mock_error("end of a query that is not active");
            m->pool->queries[m->query].available = true;
            m->pool->queries[m->query].active = false;
            m->pool->queries[m->query].reset = false;
            scope.query_active = false;
            break;
        case C_BEGIN_CODING:
            scope.session = m->session;
            scope.parameters = m->parameters;
            scope.bound_count = m->bound_count;
            memcpy(scope.bound, m->bound, sizeof(m->bound));
            if (!m->session->bound_memory) mock_error("session without memory");
            if (m->session->op == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR && m->session->reset &&
                m->rate_control != m->session->rate_control)
                mock_error("begin restates rate control %d, the session has %d", m->rate_control, m->session->rate_control);
            for (uint32_t b = 0; b < m->bound_count; ++b) {
                const MockPicture *p = &m->bound[b];
                if (p->slot >= 0 && (!m->session->slots[p->slot].active || m->session->slots[p->slot].image != p->view->image ||
                                     m->session->slots[p->slot].layer != p->layer))
                    mock_error("begin binds slot %d to a picture it does not hold", p->slot);
                for (uint32_t o = 0; o < b; ++o) if (same_picture(&m->bound[o], p)) mock_error("picture bound twice");
            }
            break;
        case C_CONTROL:
            if (m->control & VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR) {
                scope.session->reset = true;
                scope.session->rate_control = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR;
                memset(scope.session->slots, 0, sizeof(scope.session->slots));
                scope.session->poc = (H264PocState){0};
                scope.session->ref_count = 0;
            }
            if (m->control & VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR) scope.session->rate_control = m->rate_control;
            break;
        case C_DECODE: execute_decode(&scope, m); break;
        case C_ENCODE: execute_encode(&scope, m); break;
        case C_END_CODING:
            if (scope.query_active) mock_error("coding scope ends with an active query");
            scope.session = NULL;
            break;
        }
    }
}

static VkResult VKAPI_CALL mock_QueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *submits, VkFence fence)
{
    for (uint32_t s = 0; s < count; ++s) {
        for (uint32_t w = 0; w < submits[s].waitSemaphoreInfoCount; ++w) {
            VkSemaphore semaphore = submits[s].pWaitSemaphoreInfos[w].semaphore;
            if (!semaphore->signaled) mock_error("wait on a semaphore nothing signals");
            semaphore->signaled = false;
        }
        for (uint32_t c = 0; c < submits[s].commandBufferInfoCount; ++c) execute(queue, submits[s].pCommandBufferInfos[c].commandBuffer);
        for (uint32_t g = 0; g < submits[s].signalSemaphoreInfoCount; ++g) {
            VkSemaphore semaphore = submits[s].pSignalSemaphoreInfos[g].semaphore;
            if (semaphore->signaled) mock_error("signal of a signaled binary semaphore");
            semaphore->signaled = true;
        }
    }
    if (fence) {
        if (fence->signaled) mock_error("submit with a signaled fence");
        fence->signaled = true;
    }
    return VK_SUCCESS;
}

/* The first form, for the recorder: with timeline semaphores only. */
static VkResult VKAPI_CALL mock_QueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence)
{
    for (uint32_t s = 0; s < count; ++s) {
        const VkTimelineSemaphoreSubmitInfo *t = find_next(submits[s].pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
        if (!t || t->waitSemaphoreValueCount != submits[s].waitSemaphoreCount || t->signalSemaphoreValueCount != submits[s].signalSemaphoreCount) {
            mock_error("submit without the values of its semaphores");
            return VK_ERROR_UNKNOWN;
        }
        for (uint32_t w = 0; w < submits[s].waitSemaphoreCount; ++w)
            if (!submits[s].pWaitSemaphores[w]->timeline || submits[s].pWaitSemaphores[w]->value < t->pWaitSemaphoreValues[w])
                mock_error("wait on a value nothing signals");
        for (uint32_t c = 0; c < submits[s].commandBufferCount; ++c) execute(queue, submits[s].pCommandBuffers[c]);
        for (uint32_t g = 0; g < submits[s].signalSemaphoreCount; ++g) {
            VkSemaphore semaphore = submits[s].pSignalSemaphores[g];
            if (!semaphore->timeline || semaphore->value >= t->pSignalSemaphoreValues[g]) mock_error("signal of a value that is not new");
            semaphore->value = t->pSignalSemaphoreValues[g];
        }
    }
    if (fence) {
        if (fence->signaled) mock_error("submit with a signaled fence");
        fence->signaled = true;
    }
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL mock_QueueWaitIdle(VkQueue queue) { (void)queue; return VK_SUCCESS; }

/* ---- entry points ------------------------------------------------------------------------------ */

static PFN_vkVoidFunction VKAPI_CALL mock_GetDeviceProcAddr(VkDevice d, const char *name);

static const struct { const char *name; PFN_vkVoidFunction function; } functions[] = {
#define F(n) {"vk" #n, (PFN_vkVoidFunction)mock_##n}
    F(EnumerateInstanceVersion), F(EnumerateInstanceExtensionProperties), F(CreateInstance), F(DestroyInstance),
    F(EnumeratePhysicalDevices), F(GetPhysicalDeviceProperties), F(GetPhysicalDeviceProperties2), F(GetPhysicalDeviceFeatures),
    F(GetPhysicalDeviceFeatures2), F(GetPhysicalDeviceQueueFamilyProperties), F(GetPhysicalDeviceQueueFamilyProperties2),
    F(GetPhysicalDeviceMemoryProperties), F(GetPhysicalDeviceMemoryProperties2), F(GetPhysicalDeviceFormatProperties), F(GetPhysicalDeviceImageFormatProperties),
    F(GetPhysicalDeviceSparseImageFormatProperties), F(EnumerateDeviceLayerProperties),
    F(EnumerateDeviceExtensionProperties), F(GetPhysicalDeviceVideoCapabilitiesKHR), F(GetPhysicalDeviceVideoFormatPropertiesKHR),
    F(CreateDevice), F(DestroyDevice), F(GetDeviceProcAddr), F(GetDeviceQueue), F(DeviceWaitIdle), F(AllocateMemory), F(FreeMemory),
    F(MapMemory), F(InvalidateMappedMemoryRanges), F(CreateBuffer), F(DestroyBuffer), F(GetBufferMemoryRequirements),
    F(BindBufferMemory), F(CreateImage), F(DestroyImage), F(GetImageMemoryRequirements), F(BindImageMemory), F(CreateImageView),
    F(DestroyImageView), F(CreateCommandPool), F(DestroyCommandPool), F(AllocateCommandBuffers), F(ResetCommandBuffer),
    F(BeginCommandBuffer), F(EndCommandBuffer), F(CreateFence), F(DestroyFence), F(WaitForFences), F(ResetFences),
    F(CreateSemaphore), F(DestroySemaphore), F(CreateQueryPool), F(DestroyQueryPool), F(GetQueryPoolResults),
    F(CreateVideoSessionKHR), F(DestroyVideoSessionKHR), F(GetVideoSessionMemoryRequirementsKHR), F(BindVideoSessionMemoryKHR),
    F(CreateVideoSessionParametersKHR), F(DestroyVideoSessionParametersKHR), F(GetEncodedVideoSessionParametersKHR),
    F(CmdPipelineBarrier2), F(CmdCopyBufferToImage), F(CmdCopyImageToBuffer), F(CmdResetQueryPool), F(CmdBeginQuery),
    F(CmdEndQuery), F(CmdBeginVideoCodingKHR), F(CmdControlVideoCodingKHR), F(CmdEndVideoCodingKHR), F(CmdDecodeVideoKHR),
    F(CmdEncodeVideoKHR), F(QueueSubmit), F(QueueSubmit2), F(QueueWaitIdle),
#undef F
};

static PFN_vkVoidFunction lookup(const char *name)
{
    if (!name) return NULL;
    for (size_t i = 0; i < sizeof(functions) / sizeof(functions[0]); ++i)
        if (!strcmp(functions[i].name, name)) return functions[i].function;
    /* The KHR names of what the mock offers as core. */
    if (!strcmp(name, "vkQueueSubmit2KHR")) return (PFN_vkVoidFunction)mock_QueueSubmit2;
    if (!strcmp(name, "vkCmdPipelineBarrier2KHR")) return (PFN_vkVoidFunction)mock_CmdPipelineBarrier2;
    return NULL;
}

static PFN_vkVoidFunction VKAPI_CALL mock_GetDeviceProcAddr(VkDevice d, const char *name) { (void)d; return lookup(name); }

EXPORT VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *version)
{
    if (*version < 7) return VK_ERROR_INCOMPATIBLE_DRIVER;
    *version = 7;
    return VK_SUCCESS;
}

EXPORT PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *name)
{
    (void)instance;
    if (!name || (strncmp(name, "vkGetPhysicalDevice", 19) && strncmp(name, "vkEnumerateDevice", 17))) return NULL;
    return lookup(name);
}

EXPORT PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name)
{
    (void)instance;
    if (name && !strcmp(name, "vk_icdNegotiateLoaderICDInterfaceVersion")) return (PFN_vkVoidFunction)vk_icdNegotiateLoaderICDInterfaceVersion;
    if (name && !strcmp(name, "vk_icdGetPhysicalDeviceProcAddr")) return (PFN_vkVoidFunction)vk_icdGetPhysicalDeviceProcAddr;
    if (name && !strcmp(name, "vk_icdGetInstanceProcAddr")) return (PFN_vkVoidFunction)vk_icdGetInstanceProcAddr;
    return lookup(name);
}
