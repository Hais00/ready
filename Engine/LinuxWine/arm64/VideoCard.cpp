// SPDX-License-Identifier: GPL-3.0-only
// The card's own decoder, through Vulkan Video. NVIDIA and RADV offer it on
// the device that draws the pages, so a picture never leaves the card.
//
// Codecs, sizes and picture layouts are what the driver answers for a profile.
// No vendor, chip or generation is named here.
#include "Video.hpp"
#include <algorithm>
#include <cstring>
#include <type_traits>

namespace ready_video {
namespace {

constexpr unsigned avc = 0, hevc = UINT32_MAX; // native profiles, outside the guest wire

struct Profile {
    unsigned id, bitDepth;
    VkVideoProfileInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR};
    VkVideoDecodeVP9ProfileInfoKHR nine{VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR};
    VkVideoDecodeAV1ProfileInfoKHR one{VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR};
    VkVideoDecodeH264ProfileInfoKHR h264{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR};
    VkVideoDecodeH265ProfileInfoKHR h265{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR};
    StdVideoH265LevelIdc level265{};
    uint32_t maxRefs = 0;
    StdVideoH264LevelIdc level{};
    VkVideoProfileListInfoKHR list{VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR};

    Profile(unsigned profile, bool grain, const AVCFrame *first = nullptr, unsigned bits = 8)
        : id(profile), bitDepth(bits)
    {
        nine.stdProfile = bits == 10 ? STD_VIDEO_VP9_PROFILE_2 : STD_VIDEO_VP9_PROFILE_0;
        one.stdProfile = STD_VIDEO_AV1_PROFILE_MAIN;
        one.filmGrainSupport = grain;
        info.pNext = av1() ? static_cast<const void *>(&one) : &nine;
        if (first) {
            h264.stdProfileIdc = first->sequence.profile_idc;
            h264.pictureLayout = VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR;
            info.pNext = &h264;
            maxRefs = first->sequence.max_num_ref_frames;
            level = first->sequence.level_idc;
        }
        info.videoCodecOperation = operation(id);
        info.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
        info.lumaBitDepth = info.chromaBitDepth = bits == 10 ? VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR : VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
        list.profileCount = 1;
        list.pProfiles = &info;
    }
    explicit Profile(const HEVCFrame &first) : Profile(hevc, false, nullptr, 10)
    {
        h265.stdProfileIdc = STD_VIDEO_H265_PROFILE_IDC_MAIN_10;
        info.pNext = &h265;
        maxRefs = first.sequence->pDecPicBufMgr->max_dec_pic_buffering_minus1[0];
        level265 = first.sequence->pProfileTierLevel->general_level_idc;
    }
    Profile(const Profile &) = delete;
    bool native() const { return id == avc || id == hevc; }
    bool av1() const { return id == READY_VIDEO_AV1; }
    uint32_t references() const { return native() ? maxRefs : av1() ? 7 : 3; } // that one frame names
    static VkVideoCodecOperationFlagBitsKHR operation(unsigned id)
    {
        if (id == hevc) return VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
        if (id == avc) return VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
        return id == READY_VIDEO_AV1 ? VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR : VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
    }
    static const char *extension(unsigned id)
    {
        if (id == hevc) return VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME;
        if (id == avc) return VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME;
        return id == READY_VIDEO_AV1 ? VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME : VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME;
    }
};

constexpr unsigned codecs[] = {READY_VIDEO_VP9, READY_VIDEO_AV1};
// Both codecs keep eight pictures. The one being decoded needs a place too.
constexpr uint32_t kept = 8, places = kept + 1;

// What the driver says of one profile, and how it wants the pictures.
struct Ability {
    VkVideoCapabilitiesKHR limits{VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR};
    bool direct = false;
    bool separate = false; // the picture that comes out is not the one that is kept
    VkVideoFormatPropertiesKHR kept{VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR}, out{VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR};
};

bool format(Device &device, const Profile &profile, VkImageUsageFlags usage, VkVideoFormatPropertiesKHR &found)
{
    const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceVideoFormatPropertiesKHR>(
        device.get(device.instance, "vkGetPhysicalDeviceVideoFormatPropertiesKHR"));
    VkPhysicalDeviceVideoFormatInfoKHR info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR, &profile.list};
    info.imageUsage = usage;
    uint32_t count = 0;
    if (!query || query(device.physical, &info, &count, nullptr) || !count) return false;
    std::vector<VkVideoFormatPropertiesKHR> formats(count, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR});
    if (query(device.physical, &info, &count, formats.data()) < 0) return false;
    formats.resize(count);
    const VkFormat wanted = profile.bitDepth == 10 ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 : Picture::format;
    const auto match = std::find_if(formats.begin(), formats.end(), [&](const auto &f) {
        return f.format == wanted && (f.imageUsageFlags & usage) == usage;
    });
    if (match == formats.end()) return false;
    found = *match;
    found.pNext = nullptr;
    return true;
}

bool ask(Device &device, const Profile &profile, bool grain, Ability &ability)
{
    const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR>(
        device.get(device.instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR"));
    VkVideoDecodeCapabilitiesKHR decode{VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR};
    VkVideoDecodeVP9CapabilitiesKHR nine{VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR};
    VkVideoDecodeAV1CapabilitiesKHR one{VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR};
    decode.pNext = profile.av1() ? static_cast<void *>(&one) : &nine;
    VkVideoDecodeH264CapabilitiesKHR h264{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR};
    VkVideoDecodeH265CapabilitiesKHR h265{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR};
    if (profile.id == avc) decode.pNext = &h264;
    if (profile.id == hevc) decode.pNext = &h265;
    ability.limits.pNext = &decode;
    if (!query || query(device.physical, &profile.info, &ability.limits)) return false;
    ability.limits.pNext = nullptr;
    if (profile.id == avc && profile.level > h264.maxLevelIdc) return false;
    if (profile.id == hevc && profile.level265 > h265.maxLevelIdc) return false;
    if (ability.limits.maxDpbSlots < (profile.native() ? profile.maxRefs + 1 : places) ||
        ability.limits.maxActiveReferencePictures < profile.references()) return false;
    constexpr VkImageUsageFlags keep = VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR,
        out = VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    // Never sample the reference pool. A distinct output is required
    // because a frame may outlive both its reference slot and this codec.
    if (device.timeline && device.samplePlanes && (decode.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR)
        && format(device, profile, keep, ability.kept)
        && format(device, profile, out | VK_IMAGE_USAGE_SAMPLED_BIT, ability.out)
        && (ability.out.imageCreateFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
        ability.direct = ability.separate = true;
        return true;
    }
    // Film grain is for the eyes only. The next frame is predicted without it.
    if (!grain && decode.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR && format(device, profile, keep | out, ability.kept)) {
        ability.out = ability.kept;
        return true;
    }
    ability.separate = true;
    return decode.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR &&
        format(device, profile, keep, ability.kept) && format(device, profile, out, ability.out);
}

struct Image {
    Device &device;
    VkImage image{};
    VkDeviceMemory memory{};
    VkImageView view{}, luma{}, chroma{};
    VkImageLayout layout;
    uint32_t layers;

    Image(Device &d, VkImageLayout l, uint32_t n) : device(d), layout(l), layers(n) {}
    ~Image()
    {
        const auto handle = device.gpu->device;
        if (chroma) device.DestroyImageView(handle, chroma, nullptr);
        if (luma) device.DestroyImageView(handle, luma, nullptr);
        if (view) device.DestroyImageView(handle, view, nullptr);
        if (image) device.DestroyImage(handle, image, nullptr);
        if (memory) device.FreeMemory(handle, memory, nullptr);
    }
    bool create(const Profile &profile, const VkVideoFormatPropertiesKHR &format, VkImageUsageFlags usage, VkExtent2D size)
    {
        const auto handle = device.gpu->device;
        const uint32_t families[]{device.family, device.gpu->family};
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &profile.list};
        info.imageType = format.imageType;
        info.format = format.format;
        info.extent = {size.width, size.height, 1};
        info.mipLevels = 1;
        info.arrayLayers = layers;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = format.imageTiling;
        info.usage = usage;
        if (usage & VK_IMAGE_USAGE_SAMPLED_BIT) info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        if (families[0] != families[1] && usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) {
            info.sharingMode = VK_SHARING_MODE_CONCURRENT;
            info.queueFamilyIndexCount = 2;
            info.pQueueFamilyIndices = families;
        }
        if (device.CreateImage(handle, &info, nullptr, &image)) return false;
        VkMemoryRequirements needs;
        device.GetImageMemoryRequirements(handle, image, &needs);
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = needs.size;
        allocation.memoryTypeIndex = device.memory(needs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (allocation.memoryTypeIndex == UINT32_MAX || device.AllocateMemory(handle, &allocation, nullptr, &memory) ||
            device.BindImageMemory(handle, image, memory, 0)) return false;
        // The view serves the decoder alone.
        VkImageViewUsageCreateInfo use{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
        use.usage = usage & ~(VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        VkImageViewCreateInfo whole{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, &use};
        whole.image = image;
        whole.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        whole.format = format.format;
        whole.components = format.componentMapping;
        whole.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
        if (device.CreateImageView(handle, &whole, nullptr, &view)) return false;
        if (!(usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return true;

        // A samplerless texelFetch reads independent UNORM components.
        // P010 stores its ten significant bits at the high end of each word.
        const bool deep = profile.bitDepth == 10;
        use.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        whole.viewType = VK_IMAGE_VIEW_TYPE_2D;
        whole.components = {};
        whole.format = deep ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM;
        whole.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
        if (device.CreateImageView(handle, &whole, nullptr, &luma)) return false;
        whole.format = deep ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R8G8_UNORM;
        whole.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
        return !device.CreateImageView(handle, &whole, nullptr, &chroma);
    }
    VkVideoPictureResourceInfoKHR layer(uint32_t index, VkExtent2D size) const
    {
        VkVideoPictureResourceInfoKHR picture{VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR};
        picture.codedExtent = size;
        picture.baseArrayLayer = index;
        picture.imageViewBinding = view;
        return picture;
    }
};

struct CardDecoder final : Decoder {
    // One submission of the decode queue. `decoded` lets the copy start,
    // `copied` the next decode, which may write where the copy reads.
    struct Turn {
        VkCommandBuffer command{};
        VkFence fence{};
        VkSemaphore decoded{}, copied{};
        std::unique_ptr<Buffer> data;
        std::shared_ptr<Completion> ticket;
        std::shared_ptr<Picture> direct;
        bool busy = false;
    };
    static constexpr unsigned depth = 4;
    // What a place holds: the size of its picture, and what AV1 asks of a reference.
    struct Place {
        VkExtent2D size{};
        StdVideoDecodeAV1ReferenceInfo info{};
        StdVideoDecodeH264ReferenceInfo h264{};
        StdVideoDecodeH265ReferenceInfo h265{};
    };

    Device &device;
    Copies &copies;
    const Profile profile;
    Ability ability;
    VkExtent2D largest{};
    VkVideoSessionKHR session{};
    VkVideoSessionParametersKHR parameters{};
    std::vector<VkDeviceMemory> memory;
    std::unique_ptr<Image> reference, output;
    std::shared_ptr<Image> initial;
    std::shared_ptr<Completion> latest;
    VkCommandPool pool{};
    VkQueryPool queries{}, decodeTimes{}, transferTimes{};
    Turn turns[depth];
    Place held[places];
    std::array<int, kept> slots; // the place of each picture that the stream keeps
    unsigned next = 0;
    VkSemaphore before{};        // the copy that the next decode waits for
    bool started = false;

    CardDecoder(Device &d, Copies &c, unsigned id, bool grain, const AVCFrame *input = nullptr, unsigned bits = 8) :
        device(d), copies(c), profile(id, grain, input, bits) { slots.fill(-1); }
    CardDecoder(Device &d, Copies &c, const HEVCFrame &first) : device(d), copies(c), profile(first) { slots.fill(-1); }
    const char *name() const override { return "card"; }

    ~CardDecoder() override
    {
        const auto handle = device.gpu->device;
        // Cache every outstanding query before its pool is destroyed.
        // Consumers of retained pictures may check the result concurrently.
        if (latest) latest->complete(true);
        for (auto &turn : turns)
            // Work that does not end may still use everything: leave it all.
            if (turn.busy && device.WaitForFences(handle, 1, &turn.fence, VK_TRUE, device.timeline ? Device::timeout : patience)) {
                if (device.timeline) Device::stalled("decode drain");
                reference.release(), output.release();
                for (auto &other : turns) other.data.release();
                return;
            }
        if (!device.timeline) {
            std::lock_guard serial(*device.queue);
            device.QueueWaitIdle(device.gpu->queue); // legacy copies
        }
        for (auto &turn : turns) {
            if (turn.fence) device.DestroyFence(handle, turn.fence, nullptr);
            if (turn.decoded) device.DestroySemaphore(handle, turn.decoded, nullptr);
            if (turn.copied) device.DestroySemaphore(handle, turn.copied, nullptr);
        }
        if (queries) device.DestroyQueryPool(handle, queries, nullptr);
        if (decodeTimes) device.DestroyQueryPool(handle, decodeTimes, nullptr);
        if (transferTimes) device.DestroyQueryPool(handle, transferTimes, nullptr);
        if (pool) device.DestroyCommandPool(handle, pool, nullptr);
        if (parameters) device.DestroyVideoSessionParametersKHR(handle, parameters, nullptr);
        if (session) device.DestroyVideoSessionKHR(handle, session, nullptr);
        for (const auto block : memory) device.FreeMemory(handle, block, nullptr);
    }

    std::shared_ptr<Image> surface()
    {
        auto image = std::make_shared<Image>(device, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, 1);
        constexpr auto use = VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (!image->create(profile, ability.out, use, largest)) return nullptr;
        return image;
    }

    bool open(uint32_t width, uint32_t height, bool grain)
    {
        if (!ask(device, profile, grain, ability)) return false;
        const auto &limits = ability.limits;
        const auto whole = [](uint32_t size, uint32_t unit) { return (size + std::max(unit, 2u) - 1) / std::max(unit, 2u) * std::max(unit, 2u); };
        largest = {whole(width, limits.pictureAccessGranularity.width), whole(height, limits.pictureAccessGranularity.height)};
        if (width < limits.minCodedExtent.width || height < limits.minCodedExtent.height ||
            width > limits.maxCodedExtent.width || height > limits.maxCodedExtent.height) return false;
        largest.width = std::min(largest.width, limits.maxCodedExtent.width);
        largest.height = std::min(largest.height, limits.maxCodedExtent.height);

        const auto handle = device.gpu->device;
        VkVideoSessionCreateInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR};
        info.queueFamilyIndex = device.family;
        info.pVideoProfile = &profile.info;
        info.pictureFormat = ability.out.format;
        info.referencePictureFormat = ability.kept.format;
        info.maxCodedExtent = largest;
        info.maxDpbSlots = profile.native() ? profile.maxRefs + 1 : places;
        info.maxActiveReferencePictures = profile.references();
        info.pStdHeaderVersion = &limits.stdHeaderVersion;
        if (device.CreateVideoSessionKHR(handle, &info, nullptr, &session) || !bind()) return false;

        constexpr VkImageUsageFlags out = VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        reference = std::make_unique<Image>(device, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, info.maxDpbSlots);
        if (!reference->create(profile, ability.kept, VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | (ability.separate ? 0 : out), largest)) return false;
        if (ability.direct) {
            initial = surface();
            if (!initial) {
                // A driver can reject one plane view even after reporting
                // the format. Keep the device-local storage path available.
                ability.direct = false;
                if (!format(device, profile, out, ability.out)) return false;
            }
        }
        if (ability.separate && !ability.direct) {
            output = std::make_unique<Image>(device, VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, 1);
            if (!output->create(profile, ability.out, out, largest)) return false;
        }
        if (device.status) {
            VkQueryPoolCreateInfo result{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, &profile.info};
            result.queryType = VK_QUERY_TYPE_RESULT_STATUS_ONLY_KHR;
            result.queryCount = depth;
            if (device.CreateQueryPool(handle, &result, nullptr, &queries)) return false;
        }
        if (device.timestamp) {
            VkQueryPoolCreateInfo timer{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            timer.queryType = VK_QUERY_TYPE_TIMESTAMP;
            timer.queryCount = depth * 2;
            if (device.decodeBits && device.decodeBits <= 64 &&
                device.CreateQueryPool(handle, &timer, nullptr, &decodeTimes)) decodeTimes = {};
            if (!ability.direct && device.transferBits && device.transferBits <= 64 &&
                device.CreateQueryPool(handle, &timer, nullptr, &transferTimes)) transferTimes = {};
        }
        VkCommandPoolCreateInfo commands{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        commands.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        commands.queueFamilyIndex = device.family;
        if (device.CreateCommandPool(handle, &commands, nullptr, &pool)) return false;
        for (auto &turn : turns) {
            VkCommandBufferAllocateInfo one{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            one.commandPool = pool;
            one.commandBufferCount = 1;
            const VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            const VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            if (device.AllocateCommandBuffers(handle, &one, &turn.command) || device.CreateFence(handle, &fence, nullptr, &turn.fence) ||
                device.CreateSemaphore(handle, &semaphore, nullptr, &turn.decoded) ||
                device.CreateSemaphore(handle, &semaphore, nullptr, &turn.copied)) return false;
        }
        return true;
    }

    bool bind()
    {
        const auto handle = device.gpu->device;
        uint32_t count = 0;
        if (device.GetVideoSessionMemoryRequirementsKHR(handle, session, &count, nullptr)) return false;
        std::vector<VkVideoSessionMemoryRequirementsKHR> needs(count, {VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR});
        if (count && device.GetVideoSessionMemoryRequirementsKHR(handle, session, &count, needs.data())) return false;
        std::vector<VkBindVideoSessionMemoryInfoKHR> binds;
        for (uint32_t i = 0; i < count; ++i) {
            VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            info.allocationSize = needs[i].memoryRequirements.size;
            info.memoryTypeIndex = device.memory(needs[i].memoryRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (info.memoryTypeIndex == UINT32_MAX) info.memoryTypeIndex = device.memory(needs[i].memoryRequirements.memoryTypeBits, 0);
            VkDeviceMemory block;
            if (info.memoryTypeIndex == UINT32_MAX || device.AllocateMemory(handle, &info, nullptr, &block)) return false;
            memory.push_back(block);
            VkBindVideoSessionMemoryInfoKHR one{VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR};
            one.memoryBindIndex = needs[i].memoryBindIndex;
            one.memory = block;
            one.memorySize = info.allocationSize;
            binds.push_back(one);
        }
        return binds.empty() || !device.BindVideoSessionMemoryKHR(handle, session, uint32_t(binds.size()), binds.data());
    }

    bool completed() override { return started && ready((next + depth - 1) % depth); }

    // Before reuse, check how the previous work in this slot ended.
    Turn *ready(unsigned index)
    {
        auto &turn = turns[index];
        if (!turn.busy) return &turn;
        if (turn.ticket && !turn.ticket->complete()) return nullptr;
        const auto handle = device.gpu->device;
        if (const auto status = device.WaitForFences(handle, 1, &turn.fence, VK_TRUE, device.timeline ? Device::timeout : patience)) {
            fprintf(stderr, "Ready A64 video decode did not end, status=%d\n", status);
            return nullptr;
        }
        turn.busy = false;
        if (device.ResetFences(handle, 1, &turn.fence)) return nullptr;
        if (turn.ticket) {
            turn.ticket.reset();
            turn.direct.reset();
            return &turn;
        }
        int32_t status = VK_QUERY_RESULT_STATUS_COMPLETE_KHR;
        if (queries && device.GetQueryPoolResults(handle, queries, index, 1, sizeof status, &status, sizeof status,
                                                  VK_QUERY_RESULT_WITH_STATUS_BIT_KHR)) return nullptr;
        if (status == VK_QUERY_RESULT_STATUS_COMPLETE_KHR) return &turn;
        fprintf(stderr, "Ready A64 video decode ended with status=%d\n", status);
        return nullptr;
    }

    // `picture` is the codec's own part, complete but for the places of the references.
    template<typename Info>
    bool decode(const Frame &frame, std::span<const uint8_t> names, Info &picture, const StdVideoDecodeAV1ReferenceInfo &self,
                std::shared_ptr<Picture> target, bool convert)
    {
        const auto submitted = device.timed ? Completion::Clock::now() : Completion::Clock::time_point{};
        if (frame.depth != profile.bitDepth || (profile.bitDepth == 10 && convert)) return false;
        const VkExtent2D size{frame.width, frame.height};
        if (size.width > largest.width || size.height > largest.height || (!started && !frame.key)) return false;
        auto *turn = ready(next);
        if (!turn || device.failed) return false;
        std::shared_ptr<Image> direct;
        if (ability.direct) {
            if (target->surface)
                direct = std::static_pointer_cast<Image>(target->surface);
            else {
                direct = initial ? std::move(initial) : surface();
                if (!direct) return false;
                target->surface = direct;
                target->decoded = direct->image;
                target->luma = direct->luma;
                target->chroma = direct->chroma;
            }
        } else if (device.timeline && !target->buffer) {
            constexpr auto usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            if (!target->Buffer::create(target->bytes, usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, nullptr)) return false;
        }
        const auto round = [](VkDeviceSize value, VkDeviceSize unit) { return unit > 1 ? (value + unit - 1) / unit * unit : value; };
        const auto bytes = round(frame.data.size(), ability.limits.minBitstreamBufferSizeAlignment);
        if (!turn->data || turn->data->bytes < bytes) {
            turn->data = std::make_unique<Buffer>(device);
            if (!turn->data->create(round(bytes + bytes / 2, ability.limits.minBitstreamBufferSizeAlignment),
                                    VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR, true, &profile.list)) {
                turn->data.reset();
                return false;
            }
        }
        std::memcpy(turn->data->map, frame.data.data(), frame.data.size());
        std::memset(turn->data->map + frame.data.size(), 0, bytes - frame.data.size());
        if (!turn->data->flush()) return false;

        // A place that no kept picture has.
        int place = 0;
        while (std::find(slots.begin(), slots.end(), place) != slots.end()) ++place;
        VkVideoPictureResourceInfoKHR pictures[places];
        VkVideoDecodeAV1DpbSlotInfoKHR infos[places];
        VkVideoDecodeH264DpbSlotInfoKHR avcInfos[places];
        VkVideoDecodeH265DpbSlotInfoKHR hevcInfos[places];
        VkVideoReferenceSlotInfoKHR bound[places];
        uint32_t used = 0;
        const auto add = [&](int index, const Place &of) -> VkVideoReferenceSlotInfoKHR & {
            pictures[used] = reference->layer(uint32_t(index), of.size);
            infos[used] = {VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_DPB_SLOT_INFO_KHR, nullptr, &of.info};
            bound[used] = {VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, profile.av1() ? &infos[used] : nullptr, index, &pictures[used]};
            if (profile.id == avc) {
                avcInfos[used] = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR, nullptr, &of.h264};
                bound[used].pNext = &avcInfos[used];
            }
            if (profile.id == hevc) {
                hevcInfos[used] = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR, nullptr, &of.h265};
                bound[used].pNext = &hevcInfos[used];
            }
            return bound[used++];
        };
        for (size_t i = 0; i < names.size(); ++i) {
            if (names[i] >= kept) return false;
            const int index = frame.intra ? -1 : slots[names[i]];
            if constexpr (std::is_same_v<Info, VkVideoDecodeVP9PictureInfoKHR> || std::is_same_v<Info, VkVideoDecodeAV1PictureInfoKHR>)
                picture.referenceNameSlotIndices[i] = index;
            else if (index < 0) return false;
            if (index >= 0 && std::none_of(bound, bound + used, [&](const auto &slot) { return slot.slotIndex == index; }))
                add(index, held[index]);
        }
        const uint32_t references = used;
        held[place] = {size, self};
        if constexpr (std::is_same_v<Info, VkVideoDecodeH264PictureInfoKHR>) {
            auto &slot = held[place].h264;
            slot.FrameNum = picture.pStdPictureInfo->frame_num;
            std::copy_n(picture.pStdPictureInfo->PicOrderCnt, 2, slot.PicOrderCnt);
        }
        if constexpr (std::is_same_v<Info, VkVideoDecodeH265PictureInfoKHR>)
            held[place].h265.PicOrderCntVal = picture.pStdPictureInfo->PicOrderCntVal;
        const auto setup = add(place, held[place]);
        bound[references].slotIndex = -1; // it holds nothing yet

        const auto command = turn->command;
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (device.BeginCommandBuffer(command, &begin)) return false;
        if (!started) {
            first(command, *reference);
            if (output) first(command, *output);
        } else {
            VkMemoryBarrier2 written{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            written.srcStageMask = written.dstStageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
            written.srcAccessMask = VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
            written.dstAccessMask = VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
            VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dependency.memoryBarrierCount = 1;
            dependency.pMemoryBarriers = &written;
            device.CmdPipelineBarrier2(command, &dependency);
        }
        if (direct) first(command, *direct);
        const unsigned timeIndex = next * 2;
        if (decodeTimes) {
            device.CmdResetQueryPool(command, decodeTimes, timeIndex, 2);
            device.timestamp(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, decodeTimes, timeIndex);
        }
        if (queries) device.CmdResetQueryPool(command, queries, next, 1);
        VkVideoBeginCodingInfoKHR scope{VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR};
        scope.videoSession = session;
        scope.videoSessionParameters = parameters; // VP9 has none
        scope.referenceSlotCount = used;
        scope.pReferenceSlots = bound;
        device.CmdBeginVideoCodingKHR(command, &scope);
        if (!started) {
            VkVideoCodingControlInfoKHR reset{VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR};
            reset.flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR;
            device.CmdControlVideoCodingKHR(command, &reset);
        }
        if (queries) device.CmdBeginQuery(command, queries, next, 0);
        VkVideoDecodeInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, &picture};
        info.srcBuffer = turn->data->buffer;
        info.srcBufferRange = bytes;
        info.dstPictureResource = direct ? direct->layer(0, size) : output ? output->layer(0, size) : *setup.pPictureResource;
        info.pSetupReferenceSlot = &setup;
        info.referenceSlotCount = references;
        info.pReferenceSlots = bound;
        device.CmdDecodeVideoKHR(command, &info);
        if (queries) device.CmdEndQuery(command, queries, next);
        const VkVideoEndCodingInfoKHR end{VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR};
        device.CmdEndVideoCodingKHR(command, &end);
        if (decodeTimes) device.timestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, decodeTimes, timeIndex + 1);
        if (direct) {
            // Release decoded pixels without a copy. The renderer waits
            // on this submission's timeline value at the compute stage.
            VkImageMemoryBarrier2 done{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            done.srcStageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
            done.srcAccessMask = VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
            done.oldLayout = direct->layout;
            done.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            done.srcQueueFamilyIndex = done.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            done.image = direct->image;
            done.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &done;
            device.CmdPipelineBarrier2(command, &dependency);
        }
        if (device.EndCommandBuffer(command)) return false;

        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.waitSemaphoreCount = before ? 1 : 0;
        submit.pWaitSemaphores = &before;
        submit.pWaitDstStageMask = &stage;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &turn->decoded;
        std::shared_ptr<Completion> ticket;
        if (device.timeline) ticket = std::make_shared<Completion>(device, queries, next, latest);
        VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        if (direct) {
            timeline.signalSemaphoreValueCount = 1;
            timeline.pSignalSemaphoreValues = &ticket->value;
            submit.pNext = &timeline;
            submit.pSignalSemaphores = &device.timeline;
        }
        {
            std::lock_guard serial(device.video == device.gpu->queue ? *device.queue : device.videoQueue);
            if (device.QueueSubmit(device.video, 1, &submit, turn->fence)) return false;
        }
        turn->busy = started = true;
        before = direct ? VK_NULL_HANDLE : turn->copied;
        next = (next + 1) % depth;
        for (unsigned i = 0; i < kept; ++i) if (frame.refresh >> i & 1) slots[i] = place;
        if (direct)
            turn->direct = target;
        else {
            const auto &from = output ? *output : *reference;
            if (!copies.run(target, convert, [&](VkCommandBuffer copy, VkBuffer buffer) {
                const VkExtent2D visible = profile.native() ? VkExtent2D{target->width, target->height} : size;
                if (transferTimes) {
                    device.CmdResetQueryPool(copy, transferTimes, timeIndex, 2);
                    device.timestamp(copy, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, transferTimes, timeIndex);
                }
                take(copy, from, output ? 0 : uint32_t(place), visible, buffer, *target);
                if (transferTimes) device.timestamp(copy, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, transferTimes, timeIndex + 1);
            }, turn->decoded, turn->copied, {}, ticket ? ticket->value : 0)) return false;
        }
        if (ticket) {
            if (device.timed) {
                ticket->direct = bool(direct);
                ticket->decodeTimes = decodeTimes;
                ticket->transferTimes = transferTimes;
                ticket->submitted = submitted;
                ticket->cpuSubmit = std::chrono::duration<double, std::milli>(Completion::Clock::now() - submitted).count();
            }
            target->completion = turn->ticket = latest = std::move(ticket);
        }
        return true;
    }

    void first(VkCommandBuffer command, const Image &image)
    {
        VkImageMemoryBarrier2 change{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        change.dstStageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
        change.dstAccessMask = VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
        change.newLayout = image.layout;
        change.srcQueueFamilyIndex = change.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        change.image = image.image;
        change.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, image.layers};
        VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &change;
        device.CmdPipelineBarrier2(command, &dependency);
    }

    // On the graphics queue. The semaphores order it between two decodes.
    void take(VkCommandBuffer command, const Image &from, uint32_t layer, VkExtent2D size, VkBuffer buffer, const Picture &to)
    {
        VkImageMemoryBarrier change{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        change.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        change.oldLayout = from.layout;
        change.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        change.srcQueueFamilyIndex = change.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        change.image = from.image;
        change.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
        device.CmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                  0, nullptr, 0, nullptr, 1, &change);
        // Row lengths are in plane texels: one word for Y and a pair
        // of words for interleaved CbCr in P010.
        const uint32_t bytes = profile.bitDepth == 10 ? 2 : 1;
        VkBufferImageCopy planes[2]{};
        planes[0].bufferOffset = to.planes[0].offset;
        planes[0].bufferRowLength = uint32_t(to.planes[0].rowPitch / bytes);
        planes[0].imageSubresource = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, layer, 1};
        planes[0].imageExtent = {size.width, size.height, 1};
        planes[1].bufferOffset = to.planes[1].offset;
        planes[1].bufferRowLength = uint32_t(to.planes[1].rowPitch / (2 * bytes));
        planes[1].imageSubresource = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, layer, 1};
        planes[1].imageExtent = {(size.width + 1) / 2, (size.height + 1) / 2, 1};
        device.CmdCopyImageToBuffer(command, from.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 2, planes);
        change.srcAccessMask = change.dstAccessMask = 0;
        std::swap(change.oldLayout, change.newLayout);
        device.CmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                                  0, nullptr, 0, nullptr, 1, &change);
    }

    bool decode(const HEVCFrame &frame, std::shared_ptr<Picture> target) override
    {
        if (profile.id != hevc || frame.count > profile.maxRefs || target->width > frame.width || target->height > frame.height)
            return false;
        if (!parameters) {
            const VkVideoDecodeH265SessionParametersAddInfoKHR add{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR,
                nullptr, 1, frame.video, 1, frame.sequence, 1, frame.parameters};
            const VkVideoDecodeH265SessionParametersCreateInfoKHR sets{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR,
                nullptr, 1, 1, 1, &add};
            const VkVideoSessionParametersCreateInfoKHR create{VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR,
                &sets, 0, VK_NULL_HANDLE, session};
            if (device.CreateVideoSessionParametersKHR(device.gpu->device, &create, nullptr, &parameters)) return false;
        }
        auto info = frame.picture;
        for (size_t i = 0; i < frame.count; ++i) {
            const auto slot = frame.references[i];
            if (slot >= kept || slots[slot] < 0 || held[slots[slot]].h265.PicOrderCntVal != info.PicOrderCntVal - int(i) - 1)
                return false;
            info.RefPicSetStCurrBefore[i] = uint8_t(slots[slot]);
        }
        constexpr uint32_t offset = 0;
        VkVideoDecodeH265PictureInfoKHR picture{VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR, nullptr, &info, 1, &offset};
        return decode(frame, std::span(frame.references).first(frame.count), picture, {}, std::move(target), false);
    }

    bool decode(const AVCFrame &frame, std::shared_ptr<Picture> target) override
    {
        if (profile.id != avc || frame.references.size() > profile.maxRefs || frame.slices.empty() ||
            target->width > frame.width || target->height > frame.height) return false;
        if (!parameters) {
            const VkVideoDecodeH264SessionParametersAddInfoKHR add{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR,
                nullptr, 1, &frame.sequence, 1, &frame.parameters};
            const VkVideoDecodeH264SessionParametersCreateInfoKHR sets{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR,
                nullptr, 1, 1, &add};
            const VkVideoSessionParametersCreateInfoKHR create{VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR,
                &sets, 0, VK_NULL_HANDLE, session};
            if (device.CreateVideoSessionParametersKHR(device.gpu->device, &create, nullptr, &parameters)) return false;
        }
        VkVideoDecodeH264PictureInfoKHR picture{VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR, nullptr,
            &frame.picture, uint32_t(frame.slices.size()), frame.slices.data()};
        return decode(frame, frame.references, picture, {}, std::move(target), false);
    }

    bool decode(const VP9Frame &frame, std::shared_ptr<Picture> target, bool convert) override
    {
        VkVideoDecodeVP9PictureInfoKHR picture{VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR};
        picture.pStdPictureInfo = &frame.info;
        picture.compressedHeaderOffset = frame.compressed;
        picture.tilesOffset = frame.tiles;
        return decode(frame, frame.references, picture, {}, std::move(target), convert);
    }

    bool decode(const AV1Frame &frame, const AV1Stream &stream, std::shared_ptr<Picture> target, bool convert) override
    {
        if (!parameters) {
            VkVideoDecodeAV1SessionParametersCreateInfoKHR sequence{VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR};
            sequence.pStdSequenceHeader = &stream.sequence();
            VkVideoSessionParametersCreateInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR, &sequence};
            info.videoSession = session;
            if (device.CreateVideoSessionParametersKHR(device.gpu->device, &info, nullptr, &parameters)) return false;
        }
        StdVideoDecodeAV1ReferenceInfo self{};
        self.flags.disable_frame_end_update_cdf = frame.info.flags.disable_frame_end_update_cdf;
        self.flags.segmentation_enabled = frame.info.flags.segmentation_enabled;
        self.frame_type = uint8_t(frame.info.frame_type);
        self.RefFrameSignBias = frame.signBias;
        self.OrderHint = frame.info.OrderHint;
        std::copy_n(frame.info.OrderHints, STD_VIDEO_AV1_NUM_REF_FRAMES, self.SavedOrderHints);
        VkVideoDecodeAV1PictureInfoKHR picture{VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR};
        picture.pStdPictureInfo = &frame.info;
        picture.frameHeaderOffset = frame.header;
        picture.tileCount = uint32_t(frame.offsets.size());
        picture.pTileOffsets = frame.offsets.data();
        picture.pTileSizes = frame.sizes.data();
        return decode(frame, frame.references, picture, self, std::move(target), convert);
    }
};
}

bool Device::find(ReadyLinuxFeatures &features, VkVideoCodecOperationFlagsKHR wanted)
{
    const auto families = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties2>(
        get(instance, "vkGetPhysicalDeviceQueueFamilyProperties2"));
    const auto enumerate = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(get(instance, "vkEnumerateDeviceExtensionProperties"));
    const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(get(instance, "vkGetPhysicalDeviceFeatures2"));
    if (!families || !enumerate || !query) return false;
    uint32_t count = 0;
    if (enumerate(physical, nullptr, &count, nullptr)) return false;
    std::vector<VkExtensionProperties> names(count);
    if (enumerate(physical, nullptr, &count, names.data()) < 0) return false;
    const auto has = [&](const char *name) {
        return std::any_of(names.begin(), names.end(), [name](const auto &one) { return !std::strcmp(one.extensionName, name); });
    };
    if (!has(VK_KHR_VIDEO_QUEUE_EXTENSION_NAME) || !has(VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME)) return false;
    // A native client may request one codec. A guest advertises only
    // the two codecs represented on its wire.
    constexpr unsigned candidates[] = { READY_VIDEO_VP9, READY_VIDEO_AV1, avc, hevc };
    bool usable[std::size(candidates)];
    for (size_t i = 0; i < std::size(candidates); ++i) {
        const auto id = candidates[i];
        usable[i] = (wanted ? (wanted & Profile::operation(id)) != 0 : id != avc && id != hevc) && has(Profile::extension(id));
    }
    if (usable[0]) {
        VkPhysicalDeviceFeatures2 all{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &vp9};
        query(physical, &all);
        usable[0] = vp9.videoDecodeVP9;
    }

    families(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties2> queues(count, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2});
    std::vector<VkQueueFamilyVideoPropertiesKHR> videos(count, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR});
    std::vector<VkQueueFamilyQueryResultStatusPropertiesKHR> results(count, {VK_STRUCTURE_TYPE_QUEUE_FAMILY_QUERY_RESULT_STATUS_PROPERTIES_KHR});
    for (uint32_t i = 0; i < count; ++i) queues[i].pNext = &videos[i], videos[i].pNext = &results[i];
    families(physical, &count, queues.data());
    unsigned most = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const auto &queue = queues[i].queueFamilyProperties;
        if (!(queue.queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) || !queue.queueCount ||
            (wanted && !(videos[i].videoCodecOperations & wanted))) continue;
        unsigned found = 0;
        for (size_t c = 0; c < std::size(candidates); ++c)
            found += usable[c] && videos[i].videoCodecOperations & Profile::operation(candidates[c]);
        if (found > most) most = found, family = i, operations = videos[i].videoCodecOperations, status = results[i].queryResultStatusSupport;
    }
    if (!most) return false;
    extensions = {VK_KHR_VIDEO_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME};
    for (size_t c = 0; c < std::size(candidates); ++c) {
        if (usable[c]) extensions.push_back(Profile::extension(candidates[c]));
        else operations &= ~VkVideoCodecOperationFlagsKHR(Profile::operation(candidates[c]));
    }
    if (usable[0]) features.link(vp9);
    return true;
}

std::vector<Offer> cardOffers(Device &device)
{
    std::vector<Offer> offers;
    for (const auto id : codecs) {
        const Profile profile(id, false);
        Ability ability;
        if (device.operations & Profile::operation(id) && ask(device, profile, false, ability))
            offers.push_back({id, ability.limits.maxCodedExtent.width, ability.limits.maxCodedExtent.height});
    }
    return offers;
}

std::unique_ptr<Decoder> openCardHEVC(Device &device, Copies &copies, const HEVCFrame &frame)
{
    if (!device.video || !(device.operations & Profile::operation(hevc)) || !frame.key || !frame.video || !frame.sequence ||
        !frame.parameters || !frame.sequence->pProfileTierLevel || !frame.sequence->pDecPicBufMgr) return nullptr;
    const auto count = frame.sequence->pDecPicBufMgr->max_dec_pic_buffering_minus1[0];
    if (!count || count > kept) return nullptr;
    auto decoder = std::make_unique<CardDecoder>(device, copies, frame);
    return decoder->open(frame.width, frame.height, false) ? std::move(decoder) : nullptr;
}

std::unique_ptr<Decoder> openCardAVC(Device &device, Copies &copies, const AVCFrame &frame)
{
    if (!device.video || !(device.operations & Profile::operation(avc)) || !frame.key ||
        !frame.sequence.max_num_ref_frames || frame.sequence.max_num_ref_frames > kept) return nullptr;
    auto decoder = std::make_unique<CardDecoder>(device, copies, avc, false, &frame);
    return decoder->open(frame.width, frame.height, false) ? std::move(decoder) : nullptr;
}

std::unique_ptr<Decoder> openCard(Device &device, Copies &copies, unsigned profile, uint32_t width, uint32_t height,
                                  bool grain, unsigned bitDepth)
{
    if ((bitDepth != 8 && bitDepth != 10) || !device.video || !(device.operations & Profile::operation(profile))) return nullptr;
    auto decoder = std::make_unique<CardDecoder>(device, copies, profile, grain, nullptr, bitDepth);
    return decoder->open(width, height, grain) ? std::move(decoder) : nullptr;
}
}
