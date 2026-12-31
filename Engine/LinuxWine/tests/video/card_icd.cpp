// SPDX-License-Identifier: GPL-3.0-only
// SwiftShader with a video decode queue, to test arm64/VideoCard.cpp without a
// card. Everything but Vulkan Video is SwiftShader's, so barriers, semaphores
// and copies really run.
//
// It does not decode. Each frame becomes a picture drawn from its own bytes, or
// the one that MOCK_VIDEO_PICTURES has for them (test_video_decode.py). It
// checks what a real driver may answer with a hang: slots, layouts, extents,
// alignment, session state. Every violation prints MOCK_ERROR.
//
// MOCK_VIDEO_ICD       the real SwiftShader library
// TEST_NO_STATUS        1 to disable decode result queries, as on AMD UVD
// MOCK_VIDEO_TIMESTAMPS  1 to advertise decode timestamps, none to disable both queues
// MOCK_VIDEO_PLANES    1 for sampleable decoder output, refuse for a failed view
// MOCK_VIDEO_CODECS    vp9,av1,grain,h264 (default vp9,av1,grain)
// MOCK_VIDEO_DPB       coincide, distinct or both (default)
// MOCK_VIDEO_WIDTH     the widest picture (default 4096)
// MOCK_VIDEO_ALIGN     of the bitstream (default 256)
// MOCK_VIDEO_FAIL      the decode, from 1, that ends with an error status
// MOCK_VIDEO_REFUSE    device: vkCreateDevice fails when it asks for video
// MOCK_VIDEO_TRACE     1: each frame and the pictures that it refers to, by content
#include <vulkan/vulkan.h>
#include <vulkan/vk_icd.h>
#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#define EXPORT extern "C" __attribute__((visibility("default")))

namespace {
std::recursive_mutex lock;
std::mutex queueLock;
PFN_vkGetInstanceProcAddr real;
VkInstance theInstance;
VkDevice theDevice;
unsigned errors, decodes;

void wrong(const char *format, ...)
{
    va_list list;
    va_start(list, format);
    std::fputs("MOCK_ERROR ", stderr);
    std::vfprintf(stderr, format, list);
    std::fputc('\n', stderr);
    va_end(list);
    ++errors;
}
#define CHECK(condition) do { if (!(condition)) wrong("line %d: %s", __LINE__, #condition); } while (0)

std::string setting(const char *name, const char *normal) { const char *value = getenv(name); return value ? value : normal; }
bool codec(const char *name) { return (',' + setting("MOCK_VIDEO_CODECS", "vp9,av1,grain") + ',').find(',' + std::string(name) + ',') != std::string::npos; }
uint32_t alignment() { return uint32_t(std::stoul(setting("MOCK_VIDEO_ALIGN", "256"))); }
uint32_t widest() { return uint32_t(std::stoul(setting("MOCK_VIDEO_WIDTH", "4096"))); }
VkVideoDecodeCapabilityFlagsKHR modes()
{
    const auto value = setting("MOCK_VIDEO_DPB", "both");
    return (value != "distinct" ? VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR : 0) |
           (value != "coincide" ? VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR : 0);
}
constexpr VkImageUsageFlags dpb = VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR, dst = VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR;

template<typename T> const T *in(const void *chain, VkStructureType type)
{
    for (auto *next = static_cast<const VkBaseInStructure *>(chain); next; next = next->pNext)
        if (next->sType == type) return reinterpret_cast<const T *>(next);
    return nullptr;
}
template<typename T> T *out(void *chain, VkStructureType type) { return const_cast<T *>(in<T>(chain, type)); }
template<typename T> T proc(const char *name) { return reinterpret_cast<T>(real(theInstance, name)); }
#define REAL(name) proc<PFN_vk##name>("vk" #name)
template<typename T> T handle(const void *object) { return reinterpret_cast<T>(const_cast<void *>(object)); }

constexpr VkFormat p010 = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
constexpr VkFormat nv12 = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
struct Image { uint32_t layers, width, height; VkImageUsageFlags usage; bool shared; std::vector<VkImageLayout> layout; bool deep; };
struct View { VkImage image; VkImageUsageFlags usage; };
struct Buffer { VkDeviceSize size; bool video; };
struct Slot { VkImage image{}; uint32_t layer = 0; VkExtent2D size{}; bool active = false; uint64_t hash = 0; };
struct Session {
    VkVideoCodecOperationFlagBitsKHR codec;
    bool grain, bound = false, reset = false;
    VkExtent2D most;
    uint32_t references;
    std::vector<Slot> slots;
    bool deep = false;
};
struct Parameters { Session *session; };
struct Queries { std::vector<int32_t> status; };
struct Scope { Session *session{}; std::vector<VkVideoReferenceSlotInfoKHR> bound; std::vector<VkVideoPictureResourceInfoKHR> pictures; };
struct Upload { VkBuffer buffer{}; VkDeviceMemory memory{}; };
std::map<VkImage, Image> images;
// The simulator uses a byte-wide NV12 surrogate for P010 transfer
// operations. Back each plane view with a real SwiftShader texture of
// the requested format so a shader can fetch both planes unchanged.
struct Plane { VkImage image{}; VkDeviceMemory memory{}; };
std::map<VkImage, std::array<Plane, 2>> planes;
std::map<VkImageView, View> views;
std::map<VkBuffer, Buffer> buffers;
std::map<VkCommandBuffer, Scope> scopes;
std::map<VkCommandBuffer, std::vector<Upload>> uploads;
std::map<VkBuffer, std::pair<VkDeviceMemory, VkDeviceSize>> bound;
std::map<VkDeviceMemory, uint8_t *> maps;
std::map<VkQueryPool, std::unique_ptr<Queries>> pools;

uint64_t digest(const uint8_t *data, size_t size)
{
    while (size && !data[size - 1]) --size; // the padding
    uint64_t hash = 0xcbf29ce484222325;
    for (size_t i = 0; i < size; ++i) hash = (hash ^ data[i]) * 0x100000001b3;
    return hash;
}

struct Given { uint32_t width, height; std::vector<uint8_t> pixels; };
const Given *given(uint64_t hash)
{
    static std::map<uint64_t, Given> all;
    static std::once_flag once;
    std::call_once(once, [] {
        FILE *file = fopen(setting("MOCK_VIDEO_PICTURES", "").c_str(), "rb");
        if (!file) return;
        struct { uint64_t hash; uint32_t width, height; } head;
        while (fread(&head, sizeof head, 1, file) == 1) {
            auto &one = all[head.hash];
            one = {head.width, head.height, std::vector<uint8_t>(size_t(head.width) * head.height * 3 / 2)};
            if (fread(one.pixels.data(), one.pixels.size(), 1, file) != 1) break;
        }
        fclose(file);
    });
    const auto found = all.find(hash);
    return found == all.end() ? nullptr : &found->second;
}

// --- what the driver says -------------------------------------------------

VkResult VKAPI_CALL EnumerateDeviceExtensionProperties(VkPhysicalDevice gpu, const char *layer, uint32_t *count, VkExtensionProperties *list)
{
    uint32_t total = 0;
    if (const auto result = REAL(EnumerateDeviceExtensionProperties)(gpu, layer, &total, nullptr)) return result;
    std::vector<VkExtensionProperties> all(total);
    REAL(EnumerateDeviceExtensionProperties)(gpu, layer, &total, all.data());
    const auto add = [&](const char *name) { VkExtensionProperties one{}; std::strcpy(one.extensionName, name); one.specVersion = 1; all.push_back(one); };
    if (setting("MOCK_VIDEO_CODECS", "x") != "none") add(VK_KHR_VIDEO_QUEUE_EXTENSION_NAME), add(VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME);
    if (codec("vp9")) add(VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME);
    if (codec("av1")) add(VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME);
    if (codec("h264")) add(VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME);
    if (codec("h265")) add(VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME);
    if (!list) { *count = uint32_t(all.size()); return VK_SUCCESS; }
    *count = std::min(*count, uint32_t(all.size()));
    std::copy_n(all.begin(), *count, list);
    return *count < all.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

void VKAPI_CALL GetPhysicalDeviceFeatures2(VkPhysicalDevice gpu, VkPhysicalDeviceFeatures2 *features)
{
    REAL(GetPhysicalDeviceFeatures2)(gpu, features);
    if (auto *vp9 = out<VkPhysicalDeviceVideoDecodeVP9FeaturesKHR>(features->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR))
        vp9->videoDecodeVP9 = codec("vp9");
}

void VKAPI_CALL GetPhysicalDeviceQueueFamilyProperties2(VkPhysicalDevice gpu, uint32_t *count, VkQueueFamilyProperties2 *list)
{
    uint32_t total = 0;
    REAL(GetPhysicalDeviceQueueFamilyProperties2)(gpu, &total, nullptr);
    if (!list) { *count = total + 1; return; }
    REAL(GetPhysicalDeviceQueueFamilyProperties2)(gpu, &total, list);
    const auto timing = setting("MOCK_VIDEO_TIMESTAMPS", "");
    if (timing == "none") for (uint32_t i = 0; i < total; ++i) list[i].queueFamilyProperties.timestampValidBits = 0;
    list[total].queueFamilyProperties = {VK_QUEUE_VIDEO_DECODE_BIT_KHR, 1, timing == "1" ? 48u : 0u, {1, 1, 1}};
    if (auto *video = out<VkQueueFamilyVideoPropertiesKHR>(list[total].pNext, VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR))
        video->videoCodecOperations = (codec("vp9") ? VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR : 0) |
            (codec("av1") ? VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR : 0) | (codec("h264") ? VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR : 0) |
            (codec("h265") ? VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR : 0);
    if (auto *status = out<VkQueueFamilyQueryResultStatusPropertiesKHR>(list[total].pNext, VK_STRUCTURE_TYPE_QUEUE_FAMILY_QUERY_RESULT_STATUS_PROPERTIES_KHR))
        status->queryResultStatusSupport = setting("TEST_NO_STATUS", "0") != "1";
    *count = total + 1;
}

VkResult check(const VkVideoProfileInfoKHR *profile)
{
    const bool deep = profile->lumaBitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
    if (profile->chromaSubsampling != VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR || profile->chromaBitDepth != profile->lumaBitDepth ||
        (deep ? setting("MOCK_VIDEO_8BIT_ONLY", "0") == "1" : profile->lumaBitDepth != VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR))
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    if (profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR && codec("vp9")) {
        const auto *vp9 = in<VkVideoDecodeVP9ProfileInfoKHR>(profile->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR);
        return vp9 && vp9->stdProfile == (deep ? STD_VIDEO_VP9_PROFILE_2 : STD_VIDEO_VP9_PROFILE_0)
            ? VK_SUCCESS : VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR;
    }
    const auto *av1 = in<VkVideoDecodeAV1ProfileInfoKHR>(profile->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR);
    if (profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR && codec("av1") && av1 &&
        av1->stdProfile == STD_VIDEO_AV1_PROFILE_MAIN && (!av1->filmGrainSupport || codec("grain")))
        return VK_SUCCESS;
    const auto *h265 = in<VkVideoDecodeH265ProfileInfoKHR>(profile->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR);
    if (profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR && codec("h265") && deep && h265 &&
        h265->stdProfileIdc == STD_VIDEO_H265_PROFILE_IDC_MAIN_10) return VK_SUCCESS;
    const auto *h264 = in<VkVideoDecodeH264ProfileInfoKHR>(profile->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR);
    if (profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR && codec("h264") && h264 &&
        h264->pictureLayout == VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR &&
        (h264->stdProfileIdc == STD_VIDEO_H264_PROFILE_IDC_BASELINE || h264->stdProfileIdc == STD_VIDEO_H264_PROFILE_IDC_MAIN ||
         h264->stdProfileIdc == STD_VIDEO_H264_PROFILE_IDC_HIGH)) return VK_SUCCESS;
    return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
}

VkResult VKAPI_CALL GetPhysicalDeviceVideoCapabilitiesKHR(VkPhysicalDevice, const VkVideoProfileInfoKHR *profile, VkVideoCapabilitiesKHR *limits)
{
    if (const auto result = check(profile)) return result;
    auto *decode = out<VkVideoDecodeCapabilitiesKHR>(limits->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR);
    CHECK(decode);
    if (decode) decode->flags = modes();
    const bool av1 = profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
    const bool h264 = profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
    const bool h265 = profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
    CHECK(h265 ? !!in<VkVideoDecodeH265CapabilitiesKHR>(limits->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR)
              : h264 ? !!in<VkVideoDecodeH264CapabilitiesKHR>(limits->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR)
              : av1 ? !!in<VkVideoDecodeAV1CapabilitiesKHR>(limits->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR)
              : !!in<VkVideoDecodeVP9CapabilitiesKHR>(limits->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR));
    limits->flags = 0;
    limits->minBitstreamBufferOffsetAlignment = limits->minBitstreamBufferSizeAlignment = alignment();
    limits->pictureAccessGranularity = {16, 16};
    limits->minCodedExtent = {16, 16};
    limits->maxCodedExtent = {widest(), widest()};
    limits->maxDpbSlots = 9;
    if (h265) {
        auto *limit = out<VkVideoDecodeH265CapabilitiesKHR>(limits->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR);
        limit->maxLevelIdc = STD_VIDEO_H265_LEVEL_IDC_6_2;
        limits->maxActiveReferencePictures = 8;
        std::strcpy(limits->stdHeaderVersion.extensionName, VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_EXTENSION_NAME);
        limits->stdHeaderVersion.specVersion = VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_SPEC_VERSION;
        return VK_SUCCESS;
    }
    if (h264) {
        auto *limit = out<VkVideoDecodeH264CapabilitiesKHR>(limits->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR);
        limit->maxLevelIdc = STD_VIDEO_H264_LEVEL_IDC_6_2;
        limits->maxActiveReferencePictures = 8;
        std::strcpy(limits->stdHeaderVersion.extensionName, VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_EXTENSION_NAME);
        limits->stdHeaderVersion.specVersion = VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_SPEC_VERSION;
        return VK_SUCCESS;
    }
    limits->maxActiveReferencePictures = av1 ? 7 : 3;
    std::strcpy(limits->stdHeaderVersion.extensionName, av1 ? VK_STD_VULKAN_VIDEO_CODEC_AV1_DECODE_EXTENSION_NAME : VK_STD_VULKAN_VIDEO_CODEC_VP9_DECODE_EXTENSION_NAME);
    limits->stdHeaderVersion.specVersion = av1 ? VK_STD_VULKAN_VIDEO_CODEC_AV1_DECODE_SPEC_VERSION : VK_STD_VULKAN_VIDEO_CODEC_VP9_DECODE_SPEC_VERSION;
    return VK_SUCCESS;
}

VkResult VKAPI_CALL GetPhysicalDeviceVideoFormatPropertiesKHR(VkPhysicalDevice, const VkPhysicalDeviceVideoFormatInfoKHR *info, uint32_t *count,
                                                              VkVideoFormatPropertiesKHR *list)
{
    const auto *profiles = in<VkVideoProfileListInfoKHR>(info->pNext, VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR);
    CHECK(profiles && profiles->profileCount == 1);
    if (!profiles || check(profiles->pProfiles)) return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if ((info->imageUsage & (dpb | dst)) == (dpb | dst) && !(modes() & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR))
        return VK_ERROR_IMAGE_USAGE_NOT_SUPPORTED_KHR;
    if (!list) { *count = 1; return VK_SUCCESS; }
    list->format = profiles->pProfiles->lumaBitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR &&
        setting("MOCK_VIDEO_NV12_ONLY", "0") != "1" ? p010 : nv12;
    list->componentMapping = {};
    list->imageCreateFlags = setting("MOCK_VIDEO_PLANES", "0") != "0" && (info->imageUsage & dst)
        ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
    list->imageType = VK_IMAGE_TYPE_2D;
    list->imageTiling = VK_IMAGE_TILING_OPTIMAL;
    list->imageUsageFlags = dpb | dst | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    *count = 1;
    return VK_SUCCESS;
}

// --- the device -----------------------------------------------------------

VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice gpu, const VkDeviceCreateInfo *info, const VkAllocationCallbacks *a, VkDevice *device)
{
    auto copy = *info;
    std::vector<VkDeviceQueueCreateInfo> queues;
    std::vector<const char *> names;
    for (uint32_t i = 0; i < info->queueCreateInfoCount; ++i) if (info->pQueueCreateInfos[i].queueFamilyIndex == 0) queues.push_back(info->pQueueCreateInfos[i]);
    bool video = false, vp9 = false;
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
        const char *name = info->ppEnabledExtensionNames[i];
        if (std::strncmp(name, "VK_KHR_video", 12)) names.push_back(name);
        else video = true, vp9 |= !std::strcmp(name, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME);
    }
    if (video && setting("MOCK_VIDEO_REFUSE", "") == "device") return VK_ERROR_INITIALIZATION_FAILED;
    copy.queueCreateInfoCount = uint32_t(queues.size());
    copy.pQueueCreateInfos = queues.data();
    copy.enabledExtensionCount = uint32_t(names.size());
    copy.ppEnabledExtensionNames = names.data();
    // SwiftShader ends the process for a structure that it does not know.
    VkBaseOutStructure *link = reinterpret_cast<VkBaseOutStructure *>(&copy), *cut = nullptr, *after = nullptr;
    for (; link->pNext; link = link->pNext)
        if (link->pNext->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR) {
            CHECK(vp9 && reinterpret_cast<VkPhysicalDeviceVideoDecodeVP9FeaturesKHR *>(link->pNext)->videoDecodeVP9);
            cut = link, after = link->pNext;
            link->pNext = after->pNext;
            break;
        }
    CHECK(!vp9 || after);
    const auto result = REAL(CreateDevice)(gpu, &copy, a, device);
    if (cut && cut != reinterpret_cast<VkBaseOutStructure *>(&copy)) cut->pNext = after;
    theDevice = *device;
    return result;
}

void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks *a)
{
    std::fprintf(stderr, "MOCK_SUMMARY decodes=%u errors=%u images=%zu pools=%zu\n", decodes, errors, images.size(), pools.size());
    for (auto &[command, list] : uploads)
        for (auto &one : list) REAL(DestroyBuffer)(device, one.buffer, nullptr), REAL(FreeMemory)(device, one.memory, nullptr);
    REAL(DestroyDevice)(device, a);
}

void VKAPI_CALL GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue *queue)
{
    CHECK(family < 2);
    REAL(GetDeviceQueue)(device, 0, index, queue);
}
VkResult VKAPI_CALL QueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence)
{
    std::lock_guard serial(queueLock);
    return REAL(QueueSubmit)(queue, count, submits, fence);
}
VkResult VKAPI_CALL QueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *submits, VkFence fence)
{
    std::lock_guard serial(queueLock);
    return REAL(QueueSubmit2)(queue, count, submits, fence);
}
VkResult VKAPI_CALL QueueWaitIdle(VkQueue queue)
{
    std::lock_guard serial(queueLock);
    return REAL(QueueWaitIdle)(queue);
}
VkResult VKAPI_CALL CreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo *info, const VkAllocationCallbacks *a, VkCommandPool *pool)
{
    auto copy = *info;
    copy.queueFamilyIndex = 0;
    return REAL(CreateCommandPool)(device, &copy, a, pool);
}

VkResult VKAPI_CALL CreateImage(VkDevice device, const VkImageCreateInfo *info, const VkAllocationCallbacks *a, VkImage *image)
{
    if (!(info->usage & (dpb | dst))) return REAL(CreateImage)(device, info, a, image);
    std::lock_guard guard(lock);
    CHECK(in<VkVideoProfileListInfoKHR>(info->pNext, VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR));
    CHECK(!(info->extent.width & 1 || info->extent.height & 1));
    auto copy = *info;
    copy.pNext = nullptr;
    copy.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    copy.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    // SwiftShader's NV12 plane copies carry each 16-bit P010 sample
    // as two adjacent bytes. Only this test driver translates the widths.
    const bool deep = info->format == p010;
    if (deep) { copy.format = nv12; copy.extent.width *= 2; }
    const auto result = REAL(CreateImage)(device, &copy, a, image);
    if (!result) images[*image] = {info->arrayLayers, info->extent.width, info->extent.height, info->usage, info->sharingMode == VK_SHARING_MODE_CONCURRENT,
                                   std::vector<VkImageLayout>(info->arrayLayers, VK_IMAGE_LAYOUT_UNDEFINED), deep};
    return result;
}
void VKAPI_CALL DestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks *a)
{
    std::lock_guard guard(lock);
    if (const auto it = planes.find(image); it != planes.end()) {
        for (auto &plane : it->second) {
            if (plane.image) REAL(DestroyImage)(device, plane.image, a);
            if (plane.memory) REAL(FreeMemory)(device, plane.memory, a);
        }
        planes.erase(it);
    }
    images.erase(image);
    REAL(DestroyImage)(device, image, a);
}
VkResult VKAPI_CALL CreateImageView(VkDevice device, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *a, VkImageView *view)
{
    std::lock_guard guard(lock);
    const auto image = images.find(info->image);
    if (image == images.end()) return REAL(CreateImageView)(device, info, a, view);
    const auto *usage = in<VkImageViewUsageCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO);
    if (usage && usage->usage == VK_IMAGE_USAGE_SAMPLED_BIT) {
        const bool uv = info->subresourceRange.aspectMask == VK_IMAGE_ASPECT_PLANE_1_BIT;
        const auto &picture = image->second;
        CHECK(picture.shared && (picture.usage & VK_IMAGE_USAGE_SAMPLED_BIT) && !(picture.usage & dpb));
        CHECK(info->viewType == VK_IMAGE_VIEW_TYPE_2D && info->subresourceRange.layerCount == 1);
        CHECK(uv || info->subresourceRange.aspectMask == VK_IMAGE_ASPECT_PLANE_0_BIT);
        CHECK(info->format == (uv ? (picture.deep ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R8G8_UNORM)
                                   : (picture.deep ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM)));
        if (uv && setting("MOCK_VIDEO_PLANES", "") == "refuse") return VK_ERROR_FORMAT_NOT_SUPPORTED;
        auto &plane = planes[info->image][uv];
        VkImageCreateInfo create{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        create.imageType = VK_IMAGE_TYPE_2D;
        create.format = info->format;
        create.extent = {picture.width >> uv, picture.height >> uv, 1};
        create.mipLevels = create.arrayLayers = 1;
        create.samples = VK_SAMPLE_COUNT_1_BIT;
        create.tiling = VK_IMAGE_TILING_OPTIMAL;
        create.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (const auto status = REAL(CreateImage)(device, &create, a, &plane.image)) return status;
        VkMemoryRequirements needs;
        REAL(GetImageMemoryRequirements)(device, plane.image, &needs);
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = needs.size;
        if (const auto status = REAL(AllocateMemory)(device, &alloc, a, &plane.memory)) return status;
        if (const auto status = REAL(BindImageMemory)(device, plane.image, plane.memory, 0)) return status;
        auto sample = *info;
        sample.image = plane.image;
        sample.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        return REAL(CreateImageView)(device, &sample, a, view);
    }
    CHECK(info->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY && info->subresourceRange.layerCount == image->second.layers);
    auto *made = new View{info->image, usage ? usage->usage : image->second.usage};
    CHECK(!(made->usage & ~(dpb | dst)));
    views[*view = handle<VkImageView>(made)] = *made;
    return VK_SUCCESS;
}
void VKAPI_CALL DestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks *a)
{
    std::lock_guard guard(lock);
    if (views.erase(view)) delete reinterpret_cast<View *>(view);
    else REAL(DestroyImageView)(device, view, a);
}

VkResult VKAPI_CALL CreateBuffer(VkDevice device, const VkBufferCreateInfo *info, const VkAllocationCallbacks *a, VkBuffer *buffer)
{
    std::lock_guard guard(lock);
    auto copy = *info;
    const bool video = info->usage & VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR;
    if (video) {
        CHECK(in<VkVideoProfileListInfoKHR>(info->pNext, VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR));
        copy.pNext = nullptr;
        copy.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    }
    const auto result = REAL(CreateBuffer)(device, &copy, a, buffer);
    if (!result) buffers[*buffer] = {info->size, video};
    return result;
}
void VKAPI_CALL DestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks *a)
{
    std::lock_guard guard(lock);
    buffers.erase(buffer), bound.erase(buffer);
    REAL(DestroyBuffer)(device, buffer, a);
}
VkResult VKAPI_CALL BindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
    std::lock_guard guard(lock);
    bound[buffer] = {memory, offset};
    return REAL(BindBufferMemory)(device, buffer, memory, offset);
}
VkResult VKAPI_CALL MapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void **map)
{
    const auto result = REAL(MapMemory)(device, memory, offset, size, flags, map);
    std::lock_guard guard(lock);
    if (!result) maps[memory] = static_cast<uint8_t *>(*map) - offset;
    return result;
}

// --- the session ----------------------------------------------------------

VkResult VKAPI_CALL CreateVideoSessionKHR(VkDevice, const VkVideoSessionCreateInfoKHR *info, const VkAllocationCallbacks *, VkVideoSessionKHR *session)
{
    CHECK(info->queueFamilyIndex == 1 && !check(info->pVideoProfile) && info->maxDpbSlots <= 9);
    CHECK(info->maxCodedExtent.width <= widest() && !(info->maxCodedExtent.width % 16) && !(info->maxCodedExtent.height % 16));
    CHECK(info->referencePictureFormat == info->pictureFormat && info->pStdHeaderVersion);
    const auto *av1 = in<VkVideoDecodeAV1ProfileInfoKHR>(info->pVideoProfile->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR);
    auto *made = new Session{info->pVideoProfile->videoCodecOperation, av1 && av1->filmGrainSupport};
    made->deep = info->pVideoProfile->lumaBitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
    CHECK(info->pictureFormat == (made->deep ? p010 : nv12));
    made->most = info->maxCodedExtent;
    made->references = info->maxActiveReferencePictures;
    made->slots.resize(info->maxDpbSlots);
    *session = handle<VkVideoSessionKHR>(made);
    return VK_SUCCESS;
}
void VKAPI_CALL DestroyVideoSessionKHR(VkDevice, VkVideoSessionKHR session, const VkAllocationCallbacks *) { delete reinterpret_cast<Session *>(session); }
VkResult VKAPI_CALL GetVideoSessionMemoryRequirementsKHR(VkDevice, VkVideoSessionKHR, uint32_t *count, VkVideoSessionMemoryRequirementsKHR *list)
{
    if (list) for (uint32_t i = 0; i < std::min(*count, 2u); ++i) list[i].memoryBindIndex = 3 + i, list[i].memoryRequirements = {4096, 256, 1};
    *count = 2;
    return VK_SUCCESS;
}
VkResult VKAPI_CALL BindVideoSessionMemoryKHR(VkDevice, VkVideoSessionKHR session, uint32_t count, const VkBindVideoSessionMemoryInfoKHR *binds)
{
    CHECK(count == 2 && binds[0].memoryBindIndex == 3 && binds[1].memoryBindIndex == 4 && binds[0].memory && binds[1].memory && binds[1].memorySize == 4096);
    reinterpret_cast<Session *>(session)->bound = true;
    return VK_SUCCESS;
}
VkResult VKAPI_CALL CreateVideoSessionParametersKHR(VkDevice, const VkVideoSessionParametersCreateInfoKHR *info, const VkAllocationCallbacks *,
                                                    VkVideoSessionParametersKHR *parameters)
{
    auto *session = reinterpret_cast<Session *>(info->videoSession);
    if (session->codec == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
        const auto *sets = in<VkVideoDecodeH265SessionParametersCreateInfoKHR>(info->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR);
        CHECK(sets && sets->pParametersAddInfo);
        const auto &add = *sets->pParametersAddInfo;
        CHECK(add.stdVPSCount == 1 && add.stdSPSCount == 1 && add.stdPPSCount == 1);
        const auto &sps = *add.pStdSPSs;
        CHECK(sps.pProfileTierLevel && sps.pProfileTierLevel->general_profile_idc == STD_VIDEO_H265_PROFILE_IDC_MAIN_10);
        CHECK(sps.sps_video_parameter_set_id == add.pStdVPSs->vps_video_parameter_set_id &&
              sps.sps_seq_parameter_set_id == add.pStdPPSs->pps_seq_parameter_set_id);
        CHECK(sps.pDecPicBufMgr->max_dec_pic_buffering_minus1[0] == session->references &&
              sps.bit_depth_luma_minus8 == 2 && sps.bit_depth_chroma_minus8 == 2);
        *parameters = handle<VkVideoSessionParametersKHR>(new Parameters{session});
        return VK_SUCCESS;
    }
    if (session->codec == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
        const auto *sets = in<VkVideoDecodeH264SessionParametersCreateInfoKHR>(info->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR);
        CHECK(sets && sets->pParametersAddInfo && sets->pParametersAddInfo->stdSPSCount == 1 && sets->pParametersAddInfo->stdPPSCount == 1);
        const auto &sps = *sets->pParametersAddInfo->pStdSPSs;
        CHECK(sps.flags.frame_mbs_only_flag && sps.max_num_ref_frames == session->references);
        CHECK(sps.seq_parameter_set_id == sets->pParametersAddInfo->pStdPPSs->seq_parameter_set_id);
        CHECK(sps.max_num_ref_frames + 1u == session->slots.size() && !sps.bit_depth_luma_minus8 && !sps.bit_depth_chroma_minus8);
        *parameters = handle<VkVideoSessionParametersKHR>(new Parameters{session});
        return VK_SUCCESS;
    }
    CHECK(session->codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR);
    const auto *av1 = in<VkVideoDecodeAV1SessionParametersCreateInfoKHR>(info->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR);
    CHECK(av1 && av1->pStdSequenceHeader && av1->pStdSequenceHeader->pColorConfig && av1->pStdSequenceHeader->pColorConfig->BitDepth == (session->deep ? 10 : 8));
    CHECK(av1->pStdSequenceHeader->flags.film_grain_params_present == session->grain);
    *parameters = handle<VkVideoSessionParametersKHR>(new Parameters{session});
    return VK_SUCCESS;
}
void VKAPI_CALL DestroyVideoSessionParametersKHR(VkDevice, VkVideoSessionParametersKHR p, const VkAllocationCallbacks *) { delete reinterpret_cast<Parameters *>(p); }

VkResult VKAPI_CALL CreateQueryPool(VkDevice device, const VkQueryPoolCreateInfo *info, const VkAllocationCallbacks *a, VkQueryPool *pool)
{
    if (info->queryType != VK_QUERY_TYPE_RESULT_STATUS_ONLY_KHR) return REAL(CreateQueryPool)(device, info, a, pool);
    CHECK(in<VkVideoProfileInfoKHR>(info->pNext, VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR));
    std::lock_guard guard(lock);
    auto made = std::make_unique<Queries>(Queries{std::vector<int32_t>(info->queryCount, INT32_MIN)});
    *pool = handle<VkQueryPool>(made.get());
    pools[*pool] = std::move(made);
    return VK_SUCCESS;
}
void VKAPI_CALL DestroyQueryPool(VkDevice device, VkQueryPool pool, const VkAllocationCallbacks *a)
{
    std::lock_guard guard(lock);
    if (!pools.erase(pool)) REAL(DestroyQueryPool)(device, pool, a);
}
VkResult VKAPI_CALL GetQueryPoolResults(VkDevice device, VkQueryPool pool, uint32_t first, uint32_t count, size_t size, void *data, VkDeviceSize stride,
                                        VkQueryResultFlags flags)
{
    std::lock_guard guard(lock);
    const auto found = pools.find(pool);
    if (found == pools.end()) return REAL(GetQueryPoolResults)(device, pool, first, count, size, data, stride, flags);
    CHECK(count == 1 && size == 4 && flags == VK_QUERY_RESULT_WITH_STATUS_BIT_KHR && found->second->status[first] != INT32_MIN);
    std::memcpy(data, &found->second->status[first], 4);
    return VK_SUCCESS;
}
void VKAPI_CALL CmdResetQueryPool(VkCommandBuffer command, VkQueryPool pool, uint32_t first, uint32_t count)
{
    std::lock_guard guard(lock);
    const auto found = pools.find(pool);
    if (found == pools.end()) return REAL(CmdResetQueryPool)(command, pool, first, count);
    CHECK(!scopes.count(command));
    found->second->status[first] = INT32_MIN;
}
Queries *active;
uint32_t activeIndex;
void VKAPI_CALL CmdBeginQuery(VkCommandBuffer command, VkQueryPool pool, uint32_t query, VkQueryControlFlags flags)
{
    std::lock_guard guard(lock);
    const auto found = pools.find(pool);
    if (found == pools.end()) return REAL(CmdBeginQuery)(command, pool, query, flags);
    CHECK(scopes.count(command) && found->second->status[query] == INT32_MIN && !active);
    active = found->second.get(), activeIndex = query;
}
void VKAPI_CALL CmdEndQuery(VkCommandBuffer command, VkQueryPool pool, uint32_t query)
{
    std::lock_guard guard(lock);
    if (pools.find(pool) == pools.end()) return REAL(CmdEndQuery)(command, pool, query);
    CHECK(active && activeIndex == query && active->status[query] != INT32_MIN);
    active = nullptr;
}

// --- the commands ---------------------------------------------------------

void moved(const char *who, VkImage image, VkImageLayout from, VkImageLayout to, uint32_t layer, uint32_t count)
{
    const auto found = images.find(image);
    if (found == images.end()) return;
    for (uint32_t i = layer; i < layer + count; ++i) {
        if (from != VK_IMAGE_LAYOUT_UNDEFINED && from != found->second.layout[i])
            wrong("%s: layer %u is in layout %d, not %d", who, i, found->second.layout[i], from);
        found->second.layout[i] = to;
    }
}
void VKAPI_CALL CmdPipelineBarrier(VkCommandBuffer command, VkPipelineStageFlags source, VkPipelineStageFlags target, VkDependencyFlags flags, uint32_t m,
    const VkMemoryBarrier *memory, uint32_t b, const VkBufferMemoryBarrier *buffer, uint32_t n, const VkImageMemoryBarrier *image)
{
    std::lock_guard guard(lock);
    for (uint32_t i = 0; i < n; ++i)
        moved("CmdPipelineBarrier", image[i].image, image[i].oldLayout, image[i].newLayout, image[i].subresourceRange.baseArrayLayer, image[i].subresourceRange.layerCount);
    // SwiftShader has no layouts and no caches: the order is what counts.
    std::vector<VkImageMemoryBarrier> others;
    for (uint32_t i = 0; i < n; ++i) if (!images.count(image[i].image)) others.push_back(image[i]);
    REAL(CmdPipelineBarrier)(command, source, target, flags, m, memory, b, buffer, uint32_t(others.size()), others.data());
}
void VKAPI_CALL CmdPipelineBarrier2(VkCommandBuffer command, const VkDependencyInfo *info)
{
    std::lock_guard guard(lock);
    bool video = false;
    for (uint32_t i = 0; i < info->imageMemoryBarrierCount; ++i) {
        const auto &one = info->pImageMemoryBarriers[i];
        video |= images.count(one.image);
        moved("CmdPipelineBarrier2", one.image, one.oldLayout, one.newLayout, one.subresourceRange.baseArrayLayer, one.subresourceRange.layerCount);
    }
    for (uint32_t i = 0; i < info->memoryBarrierCount; ++i) video |= info->pMemoryBarriers[i].dstStageMask == VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
    if (!video) return REAL(CmdPipelineBarrier2)(command, info);
    const VkMemoryBarrier all{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    REAL(CmdPipelineBarrier)(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &all, 0, nullptr, 0, nullptr);
}
void VKAPI_CALL CmdCopyImageToBuffer(VkCommandBuffer command, VkImage image, VkImageLayout layout, VkBuffer buffer, uint32_t count, const VkBufferImageCopy *regions)
{
    VkBufferImageCopy translated[2];
    {
        std::lock_guard guard(lock);
        if (const auto found = images.find(image); found != images.end()) {
            if (found->second.deep) {
                CHECK(count == 2 && regions[0].bufferRowLength == regions[0].imageExtent.width &&
                      regions[1].bufferRowLength == regions[1].imageExtent.width &&
                      regions[1].bufferOffset == size_t(regions[0].imageExtent.width) * regions[0].imageExtent.height * 2);
                if (count != 2) return;
                std::copy_n(regions, 2, translated);
                for (auto &part : translated) {
                    part.bufferRowLength *= 2;
                    part.imageExtent.width *= 2;
                }
                regions = translated;
            }
            CHECK(found->second.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT && found->second.shared);
            for (uint32_t i = 0; i < count; ++i) moved("CmdCopyImageToBuffer", image, layout, layout, regions[i].imageSubresource.baseArrayLayer, 1);
        }
    }
    REAL(CmdCopyImageToBuffer)(command, image, layout, buffer, count, regions);
}

void VKAPI_CALL CmdBeginVideoCodingKHR(VkCommandBuffer command, const VkVideoBeginCodingInfoKHR *info)
{
    std::lock_guard guard(lock);
    auto *session = reinterpret_cast<Session *>(info->videoSession);
    const bool hasSets = session->codec != VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
    CHECK(session->bound && hasSets == !!info->videoSessionParameters && !scopes.count(command));
    CHECK(!hasSets || reinterpret_cast<Parameters *>(info->videoSessionParameters)->session == session);
    auto &scope = scopes[command];
    scope = {session, {info->pReferenceSlots, info->pReferenceSlots + info->referenceSlotCount}, {}};
    for (const auto &slot : scope.bound) scope.pictures.push_back(*slot.pPictureResource);
}
void VKAPI_CALL CmdControlVideoCodingKHR(VkCommandBuffer command, const VkVideoCodingControlInfoKHR *info)
{
    std::lock_guard guard(lock);
    CHECK(scopes.count(command) && info->flags == VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR);
    auto *session = scopes[command].session;
    session->reset = true;
    for (auto &slot : session->slots) slot.active = false;
}
void VKAPI_CALL CmdEndVideoCodingKHR(VkCommandBuffer command, const VkVideoEndCodingInfoKHR *)
{
    std::lock_guard guard(lock);
    CHECK(scopes.erase(command) == 1);
}

const View *view(const VkVideoPictureResourceInfoKHR &picture)
{
    const auto found = views.find(picture.imageViewBinding);
    CHECK(found != views.end() && !picture.codedOffset.x && !picture.codedOffset.y);
    return found == views.end() ? nullptr : &found->second;
}

void VKAPI_CALL CmdDecodeVideoKHR(VkCommandBuffer command, const VkVideoDecodeInfoKHR *info)
{
    std::lock_guard guard(lock);
    ++decodes;
    CHECK(scopes.count(command));
    auto &scope = scopes[command];
    auto &session = *scope.session;
    const bool av1 = session.codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
    CHECK(session.reset && info->pSetupReferenceSlot);
    const auto &buffer = buffers[info->srcBuffer];
    CHECK(buffer.video && info->srcBufferRange && !(info->srcBufferOffset % alignment()) && !(info->srcBufferRange % alignment()) &&
          info->srcBufferOffset + info->srcBufferRange <= buffer.size);

    // Each reference is a picture that an earlier decode left in that slot.
    CHECK(info->referenceSlotCount <= session.references && scope.bound.size() == info->referenceSlotCount + 1);
    uint32_t mask = 0;
    for (uint32_t i = 0; i < info->referenceSlotCount; ++i) {
        const auto &slot = info->pReferenceSlots[i];
        const auto &picture = *slot.pPictureResource;
        CHECK(slot.slotIndex >= 0 && slot.slotIndex < int(session.slots.size()));
        const auto &held = session.slots[slot.slotIndex];
        CHECK(!(mask >> slot.slotIndex & 1) && scope.bound[i].slotIndex == slot.slotIndex);
        mask |= 1u << slot.slotIndex;
        const auto *from = view(picture);
        CHECK(held.active && from && from->image == held.image && picture.baseArrayLayer == held.layer);
        CHECK(picture.codedExtent.width == held.size.width && picture.codedExtent.height == held.size.height);
        if (from) CHECK(images[from->image].layout[picture.baseArrayLayer] == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR);
        if (av1) {
            const auto *extra = in<VkVideoDecodeAV1DpbSlotInfoKHR>(slot.pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_DPB_SLOT_INFO_KHR);
            CHECK(extra && extra->pStdReferenceInfo);
        }
    }
    const auto place = bound[info->srcBuffer];
    const auto hash = digest(maps[place.first] + place.second + info->srcBufferOffset, info->srcBufferRange);
    const auto names = [&](const int32_t *indices, unsigned count) {
        static const bool trace = setting("MOCK_VIDEO_TRACE", "") == "1";
        uint32_t named = 0;
        std::string line;
        for (unsigned i = 0; i < count; ++i) {
            char text[20];
            if (indices[i] >= 0) named |= 1u << indices[i];
            std::snprintf(text, sizeof text, " %llx", indices[i] >= 0 ? (unsigned long long)session.slots[indices[i]].hash : 0ull);
            line += text;
        }
        CHECK(named == mask);
        if (trace) std::printf("DECODE %llx%s\n", (unsigned long long)hash, line.c_str());
    };
    bool grain = false;
    if (session.codec == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
        const auto *picture = in<VkVideoDecodeH265PictureInfoKHR>(info->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR);
        CHECK(picture && picture->pStdPictureInfo && picture->sliceSegmentCount == 1 && !picture->pSliceSegmentOffsets[0]);
        const auto &p = *picture->pStdPictureInfo;
        CHECK(session.deep && p.flags.IdrPicFlag == !info->referenceSlotCount && p.flags.IsReference);
        CHECK(p.flags.IdrPicFlag || p.NumBitsForSTRefPicSetInSlice > 0);
        const auto *setup = in<VkVideoDecodeH265DpbSlotInfoKHR>(info->pSetupReferenceSlot->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR);
        CHECK(setup && setup->pStdReferenceInfo->PicOrderCntVal == p.PicOrderCntVal);
        for (unsigned i = 0; i < 8; ++i) {
            CHECK(p.RefPicSetStCurrAfter[i] == 255 && p.RefPicSetLtCurr[i] == 255);
            if (i >= info->referenceSlotCount) { CHECK(p.RefPicSetStCurrBefore[i] == 255); continue; }
            const auto &ref = info->pReferenceSlots[i];
            const auto *extra = in<VkVideoDecodeH265DpbSlotInfoKHR>(ref.pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR);
            CHECK(extra && extra->pStdReferenceInfo->PicOrderCntVal == p.PicOrderCntVal - int(i) - 1);
            CHECK(p.RefPicSetStCurrBefore[i] == ref.slotIndex);
        }
    } else if (session.codec == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
        const auto *picture = in<VkVideoDecodeH264PictureInfoKHR>(info->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR);
        CHECK(picture && picture->pStdPictureInfo && picture->sliceCount && picture->pSliceOffsets[0] == 0);
        const auto &decoded = *picture->pStdPictureInfo;
        CHECK(decoded.flags.IdrPicFlag == !info->referenceSlotCount && decoded.flags.is_reference && !decoded.flags.field_pic_flag);
        for (unsigned i = 0; i < picture->sliceCount; ++i) {
            CHECK(picture->pSliceOffsets[i] + 5u < info->srcBufferRange);
            if (i) CHECK(picture->pSliceOffsets[i] > picture->pSliceOffsets[i - 1]);
        }
        const auto *held = in<VkVideoDecodeH264DpbSlotInfoKHR>(info->pSetupReferenceSlot->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR);
        CHECK(held && held->pStdReferenceInfo && held->pStdReferenceInfo->FrameNum == decoded.frame_num &&
              held->pStdReferenceInfo->PicOrderCnt[0] == decoded.PicOrderCnt[0]);
        for (unsigned i = 0; i < info->referenceSlotCount; ++i) {
            const auto *ref = in<VkVideoDecodeH264DpbSlotInfoKHR>(info->pReferenceSlots[i].pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR);
            CHECK(ref && ref->pStdReferenceInfo && ref->pStdReferenceInfo->PicOrderCnt[0] < decoded.PicOrderCnt[0]);
        }
    } else if (av1) {
        const auto *picture = in<VkVideoDecodeAV1PictureInfoKHR>(info->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR);
        CHECK(picture && picture->pStdPictureInfo && picture->tileCount);
        const auto &std = *picture->pStdPictureInfo;
        CHECK(std.pTileInfo && std.pQuantization && std.pSegmentation && std.pLoopFilter && std.pCDEF && std.pLoopRestoration && std.pGlobalMotion && std.pFilmGrain);
        CHECK(std.pTileInfo->TileCols * std.pTileInfo->TileRows == int(picture->tileCount));
        CHECK(picture->frameHeaderOffset < info->srcBufferRange);
        for (uint32_t i = 0; i < picture->tileCount; ++i)
            CHECK(picture->pTileOffsets[i] > picture->frameHeaderOffset && picture->pTileSizes[i] &&
                  uint64_t(picture->pTileOffsets[i]) + picture->pTileSizes[i] <= info->srcBufferRange);
        names(picture->referenceNameSlotIndices, 7);
        grain = std.flags.apply_grain;
        CHECK(!grain || session.grain);
    } else {
        const auto *picture = in<VkVideoDecodeVP9PictureInfoKHR>(info->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR);
        CHECK(picture && picture->pStdPictureInfo && picture->pStdPictureInfo->pColorConfig && picture->pStdPictureInfo->pLoopFilter && picture->pStdPictureInfo->pSegmentation);
        CHECK(picture->pStdPictureInfo->pColorConfig->BitDepth == (session.deep ? 10 : 8));
        CHECK(picture->pStdPictureInfo->profile == (session.deep ? STD_VIDEO_VP9_PROFILE_2 : STD_VIDEO_VP9_PROFILE_0));
        CHECK(!picture->uncompressedHeaderOffset && picture->compressedHeaderOffset && picture->tilesOffset > picture->compressedHeaderOffset &&
              picture->tilesOffset < info->srcBufferRange);
        names(picture->referenceNameSlotIndices, 3);
    }

    // The new picture, in a slot whose old one nothing needs any more.
    const auto &setup = *info->pSetupReferenceSlot;
    const auto &kept = *setup.pPictureResource;
    CHECK(setup.slotIndex >= 0 && setup.slotIndex < int(session.slots.size()) && !(mask >> setup.slotIndex & 1));
    CHECK(scope.bound.back().slotIndex == -1 && scope.pictures.back().baseArrayLayer == kept.baseArrayLayer);
    const auto *target = view(kept), *shown = view(info->dstPictureResource);
    const auto size = info->dstPictureResource.codedExtent;
    CHECK(size.width <= session.most.width && size.height <= session.most.height && size.width == kept.codedExtent.width && size.height == kept.codedExtent.height);
    if (!target || !shown) return;
    const bool same = target->image == shown->image && kept.baseArrayLayer == info->dstPictureResource.baseArrayLayer;
    CHECK(same ? modes() & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR : modes() & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR);
    CHECK(!same || !grain);
    CHECK(target->usage & dpb && shown->usage & dst);
    CHECK(images[target->image].layout[kept.baseArrayLayer] == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR);
    CHECK(images[shown->image].layout[info->dstPictureResource.baseArrayLayer] ==
          (same ? VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR : VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR));
    for (unsigned i = 0; i < session.slots.size(); ++i) {
        auto &slot = session.slots[i];
        if (int(i) != setup.slotIndex && slot.active && slot.image == target->image && slot.layer == kept.baseArrayLayer) slot.active = false;
    }
    session.slots[setup.slotIndex] = {target->image, kept.baseArrayLayer, size, true, hash};
    const uint32_t width = size.width + 1 & ~1u, height = size.height + 1 & ~1u;
    std::vector<uint8_t> pixels(size_t(width) * height * 3 / 2);
    if (const auto *known = given(hash)) {
        CHECK(known->width == width && known->height == height);
        if (known->pixels.size() == pixels.size()) pixels = known->pixels;
    } else {
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x) pixels[y * width + x] = uint8_t(16 + (hash + x / 8 * 13 + y / 8 * 29) % 219);
        for (uint32_t y = 0; y < height / 2; ++y)
            for (uint32_t x = 0; x < width; ++x) pixels[(height + y) * width + x] = uint8_t(16 + ((hash >> (x & 1 ? 24 : 40)) + x / 8 * 7 + y / 4 * 11) % 224);
    }
    CHECK(images[target->image].deep == session.deep && images[shown->image].deep == session.deep);
    const unsigned step = session.deep ? 2 : 1;
    if (session.deep) {
        const size_t count = pixels.size();
        pixels.resize(count * 2);
        // Keep the ten meaningful bits left-aligned. Vary bits 6 and 7
        // to expose accidental eight-bit packing or truncation.
        for (size_t i = count; i--;) {
            pixels[i * 2 + 1] = pixels[i];
            pixels[i * 2] = uint8_t((i & 3) << 6);
        }
    }
    // The pixels wait in a buffer of the command, freed when the device goes.
    Upload upload;
    VkBufferCreateInfo create{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    create.size = pixels.size();
    create.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    REAL(CreateBuffer)(theDevice, &create, nullptr, &upload.buffer);
    VkMemoryRequirements needs;
    REAL(GetBufferMemoryRequirements)(theDevice, upload.buffer, &needs);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = needs.size;
    REAL(AllocateMemory)(theDevice, &allocate, nullptr, &upload.memory);
    REAL(BindBufferMemory)(theDevice, upload.buffer, upload.memory, 0);
    void *map;
    REAL(MapMemory)(theDevice, upload.memory, 0, VK_WHOLE_SIZE, 0, &map);
    std::memcpy(map, pixels.data(), pixels.size());
    auto &list = uploads[command]; // its last recording has ended: the turn waited for the fence
    for (auto &one : list) REAL(DestroyBuffer)(theDevice, one.buffer, nullptr), REAL(FreeMemory)(theDevice, one.memory, nullptr);
    list = {upload};
    const auto draw = [&](VkImage image, uint32_t layer) {
        VkBufferImageCopy regions[2]{};
        regions[0].imageSubresource = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, layer, 1};
        regions[0].imageExtent = {width * step, height, 1};
        regions[1].bufferOffset = size_t(width) * height * step;
        regions[1].imageSubresource = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, layer, 1};
        regions[1].imageExtent = {width * step / 2, height / 2, 1};
        REAL(CmdCopyBufferToImage)(command, upload.buffer, image, VK_IMAGE_LAYOUT_GENERAL, 2, regions);
    };
    draw(shown->image, info->dstPictureResource.baseArrayLayer);
    if (const auto it = planes.find(shown->image); it != planes.end()) {
        for (unsigned uv = 0; uv < 2; ++uv) {
            VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            barrier.image = it->second[uv].image;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            REAL(CmdPipelineBarrier)(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                      0, 0, nullptr, 0, nullptr, 1, &barrier);
            const VkBufferImageCopy copy{uv ? size_t(width) * height * step : 0, 0, 0,
                                         {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {width >> uv, height >> uv, 1}};
            REAL(CmdCopyBufferToImage)(command, upload.buffer, barrier.image, barrier.newLayout, 1, &copy);
            barrier.oldLayout = barrier.newLayout;
            barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            REAL(CmdPipelineBarrier)(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                      0, 0, nullptr, 0, nullptr, 1, &barrier);
        }
    }
    if (!same) draw(target->image, kept.baseArrayLayer);
    if (active) active->status[activeIndex] = decodes == std::stoul(setting("MOCK_VIDEO_FAIL", "0")) ? VK_QUERY_RESULT_STATUS_ERROR_KHR : VK_QUERY_RESULT_STATUS_COMPLETE_KHR;
}

// --- the entry points -----------------------------------------------------

PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char *name);
PFN_vkVoidFunction own(const char *name)
{
    if (std::strncmp(name, "vk", 2)) return nullptr;
#define F(function) if (!std::strcmp(name + 2, #function)) return reinterpret_cast<PFN_vkVoidFunction>(function);
    F(EnumerateDeviceExtensionProperties) F(GetPhysicalDeviceFeatures2) F(GetPhysicalDeviceQueueFamilyProperties2)
    F(GetPhysicalDeviceVideoCapabilitiesKHR) F(GetPhysicalDeviceVideoFormatPropertiesKHR) F(CreateDevice) F(DestroyDevice) F(GetDeviceQueue)
    F(QueueSubmit) F(QueueSubmit2) F(QueueWaitIdle) F(CreateCommandPool) F(CreateImage) F(DestroyImage) F(CreateImageView) F(DestroyImageView)
    F(CreateBuffer) F(DestroyBuffer) F(BindBufferMemory) F(MapMemory) F(CreateVideoSessionKHR) F(DestroyVideoSessionKHR)
    F(GetVideoSessionMemoryRequirementsKHR) F(BindVideoSessionMemoryKHR) F(CreateVideoSessionParametersKHR) F(DestroyVideoSessionParametersKHR)
    F(CreateQueryPool) F(DestroyQueryPool) F(GetQueryPoolResults) F(CmdResetQueryPool) F(CmdBeginQuery) F(CmdEndQuery) F(CmdPipelineBarrier)
    F(CmdPipelineBarrier2) F(CmdCopyImageToBuffer) F(CmdBeginVideoCodingKHR) F(CmdControlVideoCodingKHR) F(CmdEndVideoCodingKHR)
    F(CmdDecodeVideoKHR) F(GetDeviceProcAddr)
#undef F
    return nullptr;
}
PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char *name)
{
    if (const auto function = own(name)) return function;
    return REAL(GetDeviceProcAddr)(device, name);
}
void *library()
{
    static void *const opened = dlopen(setting("MOCK_VIDEO_ICD", "").c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!opened) std::fprintf(stderr, "MOCK_ERROR MOCK_VIDEO_ICD: %s\n", dlerror()), std::abort();
    return opened;
}
VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *a, VkInstance *instance)
{
    const auto result = reinterpret_cast<PFN_vkCreateInstance>(real(nullptr, "vkCreateInstance"))(info, a, instance);
    if (!result) theInstance = *instance;
    return result;
}
}

EXPORT VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *version)
{
    *version = std::min(*version, 5u);
    return reinterpret_cast<VkResult (*)(uint32_t *)>(dlsym(library(), "vk_icdNegotiateLoaderICDInterfaceVersion"))(version);
}
EXPORT PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name)
{
    if (!real) real = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library(), "vk_icdGetInstanceProcAddr"));
    if (!std::strcmp(name, "vkCreateInstance")) return reinterpret_cast<PFN_vkVoidFunction>(CreateInstance);
    if (!std::strcmp(name, "vkGetInstanceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(vk_icdGetInstanceProcAddr);
    if (const auto function = instance ? own(name) : nullptr) return function;
    return real(instance, name);
}
EXPORT PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *name)
{
    if (!std::strncmp(name, "vkGetPhysicalDeviceVideo", 24)) return own(name);
    static const auto query = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library(), "vk_icdGetPhysicalDeviceProcAddr"));
    return query ? query(instance, name) : nullptr;
}
