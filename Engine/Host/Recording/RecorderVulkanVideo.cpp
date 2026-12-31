// SPDX-License-Identifier: GPL-3.0-only
// H.264 and HEVC through Vulkan Video: NVIDIA's encoder, and AMD's from VCN on (RADV has no
// VCE). One IDR picture at the head of each group, then P pictures that refer to the one
// before. Two pictures of references, variable bit rate, a level of quality in the middle.
// Everything that differs between the cards comes from what their driver reports.
#include "ReadyRecordingStream.h"
#include "RecorderEncoder.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {
struct Profile {
    VkVideoProfileInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR};
    VkVideoEncodeH264ProfileInfoKHR h264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR};
    VkVideoEncodeH265ProfileInfoKHR h265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR};
    VkVideoEncodeUsageInfoKHR usage{VK_STRUCTURE_TYPE_VIDEO_ENCODE_USAGE_INFO_KHR};
    VkVideoProfileListInfoKHR list{VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR};
    Profile(bool hevc, bool high)
    {
        usage.videoUsageHints = VK_VIDEO_ENCODE_USAGE_RECORDING_BIT_KHR;
        usage.videoContentHints = VK_VIDEO_ENCODE_CONTENT_DEFAULT_KHR;
        h264.stdProfileIdc = high ? STD_VIDEO_H264_PROFILE_IDC_HIGH : STD_VIDEO_H264_PROFILE_IDC_MAIN;
        h265.stdProfileIdc = STD_VIDEO_H265_PROFILE_IDC_MAIN;
        h264.pNext = h265.pNext = &usage;
        info.pNext = hevc ? static_cast<const void *>(&h265) : &h264;
        info.videoCodecOperation = hevc ? VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR : VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
        info.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
        info.lumaBitDepth = info.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
        list.profileCount = 1;
        list.pProfiles = &info;
    }
    Profile(const Profile &) = delete;
};
struct Limits {
    VkVideoEncodeH264CapabilitiesKHR h264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR};
    VkVideoEncodeH265CapabilitiesKHR h265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR};
    VkVideoEncodeCapabilitiesKHR encode{VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR};
    VkVideoCapabilitiesKHR video{VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR};
    VkResult ask(const Gpu &gpu, const Profile &profile, bool hevc)
    {
        encode.pNext = hevc ? static_cast<void *>(&h265) : &h264;
        video.pNext = &encode;
        return gpu.GetPhysicalDeviceVideoCapabilitiesKHR(gpu.device.physical, &profile.info, &video);
    }
};

class VulkanEncoder final : public RecorderEncoder {
public:
    VulkanEncoder(Gpu &g, const RecorderRequest &wanted, bool hevc, bool high, std::unique_ptr<Profile> p, const Limits &l) :
        gpu(g), request(wanted), profile(std::move(p)), limits(l), hevc(hevc), high(high)
    {
        limits.encode.pNext = limits.video.pNext = nullptr;
        try { open(); } catch (...) { close(); throw; }
    }
    ~VulkanEncoder() override { close(); }

    void prepare(VkCommandBuffer commands, unsigned slot) override
    {
        const VkImage image = sources[slot].image;
        gpu.barrier(commands, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkBufferImageCopy planesOf[] = {
            {0, planes.pitch, planes.rows, {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1}, {}, {planes.codedWidth, planes.codedHeight, 1}},
            {VkDeviceSize(planes.pitch) * planes.rows, planes.pitch / 2, planes.rows / 2, {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1}, {},
             {planes.codedWidth / 2, planes.codedHeight / 2, 1}}};
        gpu.CmdCopyBufferToImage(commands, pictures[slot], image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2, planesOf);
        gpu.barrier(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR, VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0);
    }
    void attach(const Buffer (&all)[slots]) override { for (unsigned s = 0; s < slots; ++s) pictures[s] = all[s].buffer; }
    void encode(unsigned slot, VkSemaphore written, uint64_t value, bool key, std::vector<uint8_t> &out) override;

private:
    Gpu &gpu;
    const RecorderRequest request;
    std::unique_ptr<Profile> profile;
    Limits limits;
    const bool hevc, high;
    VkBuffer pictures[slots]{};
    Image sources[slots], references; // two layers of one image: only some cards take two images
    Buffer bits;
    VkVideoSessionKHR session = VK_NULL_HANDLE;
    VkVideoSessionParametersKHR sets = VK_NULL_HANDLE;
    std::vector<VkDeviceMemory> memory;
    VkQueryPool feedback = VK_NULL_HANDLE;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    VkFence done = VK_NULL_HANDLE;
    VkExtent2D coded{};
    VkFormat sourceFormat{}, referenceFormat{};
    uint32_t quality = 0;
    int32_t constant = 0; // QP, without rate control
    uint32_t ctb = 32, smallest = 4, largest = 32;
    // Rate control: the same structures in every coding scope.
    VkVideoEncodeH264RateControlLayerInfoKHR layer264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_LAYER_INFO_KHR};
    VkVideoEncodeH265RateControlLayerInfoKHR layer265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_LAYER_INFO_KHR};
    VkVideoEncodeH264RateControlInfoKHR group264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_INFO_KHR};
    VkVideoEncodeH265RateControlInfoKHR group265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_INFO_KHR};
    VkVideoEncodeRateControlLayerInfoKHR layer{VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_LAYER_INFO_KHR};
    VkVideoEncodeRateControlInfoKHR rate{VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR};
    uint32_t number = 0; // of the picture in its group
    uint16_t groups = 0;
    bool begun = false;

    void open();
    void close();
    VkFormat format(VkImageUsageFlags usage);
    void describe();
    void plan();
    std::vector<uint8_t> written(const void *codecInfo);
};

VkFormat VulkanEncoder::format(VkImageUsageFlags usage)
{
    const VkPhysicalDeviceVideoFormatInfoKHR info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR, &profile->list, usage};
    uint32_t count = 0;
    good(gpu.GetPhysicalDeviceVideoFormatPropertiesKHR(gpu.device.physical, &info, &count, nullptr), "formats of the encoder");
    std::vector<VkVideoFormatPropertiesKHR> all(count, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR});
    good(gpu.GetPhysicalDeviceVideoFormatPropertiesKHR(gpu.device.physical, &info, &count, all.data()), "formats of the encoder");
    for (const auto &f : all)
        if (f.format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM && f.imageTiling == VK_IMAGE_TILING_OPTIMAL) {
            return f.format;
        }
    fail("the encoder does not take NV12 pictures");
}

void VulkanEncoder::open()
{
    const VkDevice device = gpu.device.device;
    codec = hevc ? READY_RECORDING_HEVC : READY_RECORDING_H264;
    name = std::string("Vulkan Video ") + (hevc ? "HEVC Main" : high ? "H.264 High" : "H.264 Main");
    uint32_t width = request.width, height = request.height;
    const auto &most = limits.video.maxCodedExtent;
    withinLimit(width, height, most.width, most.height);
    if (hevc) {
        // The coding tree block the card has, 32 first.
        const auto trees = limits.h265.ctbSizes;
        ctb = trees & VK_VIDEO_ENCODE_H265_CTB_SIZE_32_BIT_KHR ? 32 : trees & VK_VIDEO_ENCODE_H265_CTB_SIZE_64_BIT_KHR ? 64 : 16;
        const auto blocks = limits.h265.transformBlockSizes;
        largest = blocks & VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_32_BIT_KHR ? 32 : blocks & VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_16_BIT_KHR ? 16 : 8;
        smallest = blocks & VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_4_BIT_KHR ? 4 : 8;
        largest = std::min(largest, ctb);
    }
    const uint32_t stepX = std::max({limits.video.pictureAccessGranularity.width, limits.encode.encodeInputPictureGranularity.width, 16u}),
                   stepY = std::max({limits.video.pictureAccessGranularity.height, limits.encode.encodeInputPictureGranularity.height, 16u});
    coded = {aligned(std::max(width, limits.video.minCodedExtent.width), stepX), aligned(std::max(height, limits.video.minCodedExtent.height), stepY)};
    planes = {width, height, coded.width, coded.height, aligned(coded.width, 256u), coded.height, Gpu::onCard};
    bitrate = std::min<uint64_t>(request.bitrate ? request.bitrate : automaticBitrate({codec, width, height, 0, request.interval}, codec),
                                 limits.encode.maxBitrate ? limits.encode.maxBitrate : UINT32_MAX);

    VkImageCreateInfo source{};
    source.pNext = &profile->list;
    source.extent = {coded.width, coded.height, 1};
    source.usage = VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImageCreateInfo reference = source;
    reference.usage = VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR;
    reference.arrayLayers = 2;
    source.format = sourceFormat = format(source.usage);
    reference.format = referenceFormat = format(reference.usage);
    for (auto &s : sources) s = gpu.image(source, VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR, VK_IMAGE_VIEW_TYPE_2D);
    references = gpu.image(reference, VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR, VK_IMAGE_VIEW_TYPE_2D_ARRAY);

    const VkVideoSessionCreateInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR, nullptr, gpu.encode.family, 0, &profile->info,
                                           sourceFormat, coded, referenceFormat, 2, 1, &limits.video.stdHeaderVersion};
    good(gpu.CreateVideoSessionKHR(device, &info, nullptr, &session), "encoding session");
    uint32_t count = 0;
    good(gpu.GetVideoSessionMemoryRequirementsKHR(device, session, &count, nullptr), "memory of the session");
    std::vector<VkVideoSessionMemoryRequirementsKHR> needs(count, {VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR});
    good(gpu.GetVideoSessionMemoryRequirementsKHR(device, session, &count, needs.data()), "memory of the session");
    std::vector<VkBindVideoSessionMemoryInfoKHR> binds;
    for (const auto &need : needs) {
        memory.push_back(gpu.memory(need.memoryRequirements));
        binds.push_back({VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR, nullptr, need.memoryBindIndex, memory.back(), 0, need.memoryRequirements.size});
    }
    if (!binds.empty()) good(gpu.BindVideoSessionMemoryKHR(device, session, uint32_t(binds.size()), binds.data()), "memory of the session");
    plan();
    describe();
    uint32_t seenWidth = 0, seenHeight = 0;
    if (!describedSize(codec, parameters, seenWidth, seenHeight) || seenWidth != width || seenHeight != height)
        fail("the encoder's parameter sets describe " + std::to_string(seenWidth) + "x" + std::to_string(seenHeight) + " instead of " +
             std::to_string(width) + "x" + std::to_string(height));

    // The samples and what goes with samples that are written as they are.
    const VkDeviceSize step = std::max({limits.video.minBitstreamBufferSizeAlignment, limits.video.minBitstreamBufferOffsetAlignment, VkDeviceSize(256)});
    bits = gpu.buffer(aligned(VkDeviceSize(coded.width) * coded.height * 2 + 4096, step), VK_BUFFER_USAGE_VIDEO_ENCODE_DST_BIT_KHR, Gpu::forReading,
                      &profile->list);
    const VkQueryPoolVideoEncodeFeedbackCreateInfoKHR told{VK_STRUCTURE_TYPE_QUERY_POOL_VIDEO_ENCODE_FEEDBACK_CREATE_INFO_KHR, &profile->info,
        VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BUFFER_OFFSET_BIT_KHR | VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR};
    const VkQueryPoolCreateInfo pool{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, &told, 0, VK_QUERY_TYPE_VIDEO_ENCODE_FEEDBACK_KHR, 1};
    good(gpu.CreateQueryPool(device, &pool, nullptr, &feedback), "feedback of the encoder");
    const VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    good(gpu.CreateFence(device, &fence, nullptr, &done), "fence");
    commands = gpu.commands(gpu.encode);
    std::fprintf(stderr, "READY_RECORDER encoder=\"%s\" size=%ux%u coded=%ux%u bitrate=%u rate_control=%#x of %#x quality=%u of %u\n", name.c_str(),
                 width, height, coded.width, coded.height, bitrate, rate.rateControlMode, limits.encode.rateControlModes, quality,
                 limits.encode.maxQualityLevels);
}

void VulkanEncoder::close()
{
    const VkDevice device = gpu.device.device;
    gpu.DeviceWaitIdle(device);
    if (done) gpu.DestroyFence(device, done, nullptr);
    if (feedback) gpu.DestroyQueryPool(device, feedback, nullptr);
    gpu.destroy(bits);
    for (auto &s : sources) gpu.destroy(s);
    gpu.destroy(references);
    if (sets) gpu.DestroyVideoSessionParametersKHR(device, sets, nullptr);
    if (session) gpu.DestroyVideoSessionKHR(device, session, nullptr);
    for (const auto m : memory) gpu.FreeMemory(device, m, nullptr);
}

void VulkanEncoder::plan()
{
    const uint32_t levels = limits.encode.maxQualityLevels;
    quality = levels ? (levels - 1) / 2 : 0;
    const auto modes = limits.encode.rateControlModes;
    const uint32_t pictures = uint32_t(std::max(1.0, request.rate() * double(request.group) / 1e9 + 0.5));
    layer.pNext = hevc ? static_cast<const void *>(&layer265) : &layer264;
    layer.averageBitrate = layer.maxBitrate = bitrate;
    layer.frameRateNumerator = uint32_t(request.rate() * 1000 + 0.5);
    layer.frameRateDenominator = 1000;
    rate.pNext = hevc ? static_cast<const void *>(&group265) : &group264;
    rate.virtualBufferSizeInMs = 2000;
    rate.initialVirtualBufferSizeInMs = 1000;
    rate.layerCount = 1;
    rate.pLayers = &layer;
    // The groups are counted in time, so these are what is usual and not a promise.
    group264.gopFrameCount = group264.idrPeriod = group265.gopFrameCount = group265.idrPeriod = pictures;
    group264.temporalLayerCount = group265.subLayerCount = 1;
    if (modes & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR) {
        rate.rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
        layer.maxBitrate = std::min<uint64_t>(uint64_t(bitrate) * 3 / 2, limits.encode.maxBitrate ? limits.encode.maxBitrate : UINT64_MAX);
    } else if (modes & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) {
        rate.rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR;
    } else {
        rate = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR};
        rate.rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
        constant = std::clamp(23, hevc ? limits.h265.minQp : limits.h264.minQp, hevc ? limits.h265.maxQp : limits.h264.maxQp);
    }
}

std::vector<uint8_t> VulkanEncoder::written(const void *codecInfo)
{
    const VkVideoEncodeSessionParametersGetInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR, codecInfo, sets};
    size_t size = 0;
    good(gpu.GetEncodedVideoSessionParametersKHR(gpu.device.device, &info, nullptr, &size, nullptr), "parameter sets of the encoder");
    std::vector<uint8_t> out(size);
    good(gpu.GetEncodedVideoSessionParametersKHR(gpu.device.device, &info, nullptr, &size, out.data()), "parameter sets of the encoder");
    out.resize(size);
    if (size < 4 || out[0] || out[1] || (out[2] != 1 && (out[2] || out[3] != 1))) fail("the encoder's parameter sets have no start code");
    return out;
}

// What the decoder must know. The driver can change it to what the card does, so the file
// gets the driver's own copy.
void VulkanEncoder::describe()
{
    const VkVideoEncodeQualityLevelInfoKHR level{VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUALITY_LEVEL_INFO_KHR, nullptr, quality};
    VkVideoSessionParametersCreateInfoKHR create{VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR};
    create.videoSession = session;
    const auto make = [&](const void *codecInfo) {
        create.pNext = codecInfo;
        good(gpu.CreateVideoSessionParametersKHR(gpu.device.device, &create, nullptr, &sets), "parameter sets of the encoder");
    };
    const uint32_t peak = rate.layerCount ? uint32_t(layer.maxBitrate) : bitrate;
    if (!hevc) {
        StdVideoH264SequenceParameterSetVui vui{};
        vui.flags.video_signal_type_present_flag = vui.flags.color_description_present_flag = 1;
        vui.flags.aspect_ratio_info_present_flag = 1;
        vui.aspect_ratio_idc = STD_VIDEO_H264_ASPECT_RATIO_IDC_SQUARE;
        vui.video_format = 5; // unspecified: not from a camera
        vui.colour_primaries = vui.transfer_characteristics = vui.matrix_coefficients = 1; // BT.709, limited range
        vui.flags.bitstream_restriction_flag = 1; // no picture waits for another
        vui.max_num_reorder_frames = 0;
        vui.max_dec_frame_buffering = 1;
        StdVideoH264SequenceParameterSet sps{};
        const auto wanted = StdVideoH264LevelIdc([&] {
            static const uint8_t numbers[] = {10, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62};
            const unsigned need = h264Level(planes.width, planes.height, request.rate(), peak);
            unsigned at = 0;
            while (at + 1 < sizeof(numbers) && numbers[at] < need) ++at;
            return at;
        }());
        sps.level_idc = std::min(wanted, limits.h264.maxLevelIdc);
        sps.profile_idc = profile->h264.stdProfileIdc;
        sps.flags.constraint_set1_flag = !high;
        sps.flags.direct_8x8_inference_flag = sps.flags.frame_mbs_only_flag = 1;
        sps.chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
        sps.log2_max_frame_num_minus4 = 12; // no group is that long
        sps.pic_order_cnt_type = STD_VIDEO_H264_POC_TYPE_0;
        sps.log2_max_pic_order_cnt_lsb_minus4 = 12;
        sps.max_num_ref_frames = 1;
        sps.pic_width_in_mbs_minus1 = coded.width / 16 - 1;
        sps.pic_height_in_map_units_minus1 = coded.height / 16 - 1;
        sps.flags.frame_cropping_flag = coded.width != planes.width || coded.height != planes.height;
        sps.frame_crop_right_offset = (coded.width - planes.width) / 2;
        sps.frame_crop_bottom_offset = (coded.height - planes.height) / 2;
        sps.flags.vui_parameters_present_flag = 1;
        sps.pSequenceParameterSetVui = &vui;
        const auto syntax = limits.h264.stdSyntaxFlags;
        StdVideoH264PictureParameterSet pps{};
        pps.flags.transform_8x8_mode_flag = high && syntax & VK_VIDEO_ENCODE_H264_STD_TRANSFORM_8X8_MODE_FLAG_SET_BIT_KHR;
        pps.flags.entropy_coding_mode_flag = !!(syntax & VK_VIDEO_ENCODE_H264_STD_ENTROPY_CODING_MODE_FLAG_SET_BIT_KHR);
        pps.flags.deblocking_filter_control_present_flag = 1;
        const VkVideoEncodeH264SessionParametersAddInfoKHR add{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR, nullptr, 1, &sps, 1, &pps};
        const VkVideoEncodeH264SessionParametersCreateInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR, &level, 1, 1, &add};
        make(&info);
        const VkVideoEncodeH264SessionParametersGetInfoKHR both{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_GET_INFO_KHR, nullptr, VK_TRUE, VK_TRUE};
        parameters = written(&both);
        return;
    }
    StdVideoH265ProfileTierLevel tier{};
    tier.flags.general_progressive_source_flag = tier.flags.general_frame_only_constraint_flag = 1;
    tier.general_profile_idc = STD_VIDEO_H265_PROFILE_IDC_MAIN;
    static const uint8_t numbers[] = {30, 60, 63, 90, 93, 120, 123, 150, 153, 156, 180, 183, 186};
    const unsigned need = hevcLevel(planes.width, planes.height, request.rate(), peak);
    unsigned at = 0;
    while (at + 1 < sizeof(numbers) && numbers[at] < need) ++at;
    tier.general_level_idc = std::min(StdVideoH265LevelIdc(at), limits.h265.maxLevelIdc);
    StdVideoH265DecPicBufMgr buffers{};
    buffers.max_dec_pic_buffering_minus1[0] = 1;
    StdVideoH265VideoParameterSet vps{};
    vps.flags.vps_temporal_id_nesting_flag = vps.flags.vps_sub_layer_ordering_info_present_flag = 1;
    vps.pDecPicBufMgr = &buffers;
    vps.pProfileTierLevel = &tier;
    StdVideoH265SequenceParameterSetVui vui{};
    vui.flags.aspect_ratio_info_present_flag = vui.flags.video_signal_type_present_flag = vui.flags.colour_description_present_flag = 1;
    vui.aspect_ratio_idc = STD_VIDEO_H265_ASPECT_RATIO_IDC_SQUARE;
    vui.video_format = 5;
    vui.colour_primaries = vui.transfer_characteristics = vui.matrix_coeffs = 1;
    const auto syntax = limits.h265.stdSyntaxFlags;
    const auto log2 = [](uint32_t size) { return uint8_t(31 - __builtin_clz(size)); };
    StdVideoH265SequenceParameterSet sps{};
    sps.flags.sps_temporal_id_nesting_flag = sps.flags.sps_sub_layer_ordering_info_present_flag = 1;
    sps.flags.conformance_window_flag = coded.width != planes.width || coded.height != planes.height;
    sps.flags.sample_adaptive_offset_enabled_flag = !!(syntax & VK_VIDEO_ENCODE_H265_STD_SAMPLE_ADAPTIVE_OFFSET_ENABLED_FLAG_SET_BIT_KHR);
    sps.flags.amp_enabled_flag = 1;
    sps.flags.vui_parameters_present_flag = 1;
    sps.chroma_format_idc = STD_VIDEO_H265_CHROMA_FORMAT_IDC_420;
    sps.pic_width_in_luma_samples = coded.width;
    sps.pic_height_in_luma_samples = coded.height;
    sps.log2_max_pic_order_cnt_lsb_minus4 = 12;
    sps.log2_min_luma_coding_block_size_minus3 = 0;
    sps.log2_diff_max_min_luma_coding_block_size = uint8_t(log2(ctb) - 3);
    sps.log2_min_luma_transform_block_size_minus2 = uint8_t(log2(smallest) - 2);
    sps.log2_diff_max_min_luma_transform_block_size = uint8_t(log2(largest) - log2(smallest));
    sps.max_transform_hierarchy_depth_inter = sps.max_transform_hierarchy_depth_intra = uint8_t(log2(ctb) - log2(smallest));
    sps.conf_win_right_offset = (coded.width - planes.width) / 2;
    sps.conf_win_bottom_offset = (coded.height - planes.height) / 2;
    sps.pProfileTierLevel = &tier;
    sps.pDecPicBufMgr = &buffers;
    sps.pSequenceParameterSetVui = &vui;
    StdVideoH265PictureParameterSet pps{};
    pps.flags.cu_qp_delta_enabled_flag = rate.layerCount != 0;
    pps.flags.deblocking_filter_control_present_flag = 1;
    const VkVideoEncodeH265SessionParametersAddInfoKHR add{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR, nullptr, 1, &vps, 1, &sps, 1, &pps};
    const VkVideoEncodeH265SessionParametersCreateInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR, &level, 1, 1, 1, &add};
    make(&info);
    const VkVideoEncodeH265SessionParametersGetInfoKHR all{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_GET_INFO_KHR, nullptr, VK_TRUE, VK_TRUE, VK_TRUE};
    parameters = written(&all);
}

void VulkanEncoder::encode(unsigned slot, VkSemaphore ready, uint64_t value, bool key, std::vector<uint8_t> &out)
{
    if (key || !begun) { if (begun) ++groups; number = 0; }
    const bool first = number == 0;
    const uint32_t to = number & 1, from = to ^ 1;
    constexpr VkPipelineStageFlags2 encoding = VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR;
    constexpr VkAccessFlags2 wrote = VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR, both = wrote | VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR;
    gpu.begin(commands);
    if (!begun)
        gpu.barrier(commands, references.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_VIDEO_ENCODE_DPB_KHR, VK_PIPELINE_STAGE_2_NONE, 0,
                    encoding, both);
    else gpu.barrier(commands, encoding, wrote, encoding, both);
    gpu.CmdResetQueryPool(commands, feedback, 0, 1);

    const auto resource = [&](VkImageView view, uint32_t layer) {
        return VkVideoPictureResourceInfoKHR{VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, nullptr, {}, coded, layer, view};
    };
    const VkVideoPictureResourceInfoKHR source = resource(sources[slot].view, 0), images[2] = {resource(references.view, 0), resource(references.view, 1)};
    StdVideoEncodeH264ReferenceInfo now264{}, last264{};
    StdVideoEncodeH265ReferenceInfo now265{}, last265{};
    now264.primary_pic_type = first ? STD_VIDEO_H264_PICTURE_TYPE_IDR : STD_VIDEO_H264_PICTURE_TYPE_P;
    now264.FrameNum = number;
    now264.PicOrderCnt = int32_t(2 * number);
    last264.primary_pic_type = number == 1 ? STD_VIDEO_H264_PICTURE_TYPE_IDR : STD_VIDEO_H264_PICTURE_TYPE_P;
    last264.FrameNum = number - 1;
    last264.PicOrderCnt = int32_t(2 * number) - 2;
    now265.pic_type = first ? STD_VIDEO_H265_PICTURE_TYPE_IDR : STD_VIDEO_H265_PICTURE_TYPE_P;
    now265.PicOrderCntVal = int32_t(number);
    last265.pic_type = number == 1 ? STD_VIDEO_H265_PICTURE_TYPE_IDR : STD_VIDEO_H265_PICTURE_TYPE_P;
    last265.PicOrderCntVal = int32_t(number) - 1;
    const VkVideoEncodeH264DpbSlotInfoKHR nowSlot264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR, nullptr, &now264},
        lastSlot264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR, nullptr, &last264};
    const VkVideoEncodeH265DpbSlotInfoKHR nowSlot265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR, nullptr, &now265},
        lastSlot265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR, nullptr, &last265};
    const auto reference = [&](const void *info, int32_t index, uint32_t image) {
        return VkVideoReferenceSlotInfoKHR{VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, info, index, &images[image]};
    };
    const VkVideoReferenceSlotInfoKHR last = reference(hevc ? static_cast<const void *>(&lastSlot265) : &lastSlot264, int32_t(from), from),
        setup = reference(hevc ? static_cast<const void *>(&nowSlot265) : &nowSlot264, int32_t(to), to);
    VkVideoReferenceSlotInfoKHR bound[2];
    uint32_t count = 0;
    if (!first) bound[count++] = last;
    bound[count++] = reference(nullptr, -1, to); // not active yet

    const uint32_t left = group264.gopFrameCount > number ? group264.gopFrameCount - number : 1; // with this one
    VkVideoEncodeH264GopRemainingFrameInfoKHR rest264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_GOP_REMAINING_FRAME_INFO_KHR, nullptr, VK_TRUE, first, left - first, 0};
    VkVideoEncodeH265GopRemainingFrameInfoKHR rest265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_GOP_REMAINING_FRAME_INFO_KHR, nullptr, VK_TRUE, first, left - first, 0};
    VkVideoEncodeRateControlInfoKHR state = rate; // of the scope: as the last control command set it
    const void *chain = begun ? &state : nullptr;
    if (hevc ? limits.h265.requiresGopRemainingFrames : limits.h264.requiresGopRemainingFrames) {
        rest264.pNext = rest265.pNext = chain;
        chain = hevc ? static_cast<const void *>(&rest265) : &rest264;
    }
    VkVideoBeginCodingInfoKHR coding{VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR, chain, 0, session, sets, count, bound};
    gpu.CmdBeginVideoCodingKHR(commands, &coding);
    if (!begun) {
        VkVideoEncodeQualityLevelInfoKHR level{VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUALITY_LEVEL_INFO_KHR, &state, quality};
        const VkVideoCodingControlInfoKHR control{VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR, &level, VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR |
            VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR | VK_VIDEO_CODING_CONTROL_ENCODE_QUALITY_LEVEL_BIT_KHR};
        gpu.CmdControlVideoCodingKHR(commands, &control);
    }
    gpu.CmdBeginQuery(commands, feedback, 0, 0);

    StdVideoEncodeH264ReferenceListsInfo lists264{};
    std::memset(lists264.RefPicList0, STD_VIDEO_H264_NO_REFERENCE_PICTURE, sizeof(lists264.RefPicList0));
    std::memset(lists264.RefPicList1, STD_VIDEO_H264_NO_REFERENCE_PICTURE, sizeof(lists264.RefPicList1));
    if (!first) lists264.RefPicList0[0] = uint8_t(from);
    StdVideoEncodeH264PictureInfo picture264{};
    picture264.flags.IdrPicFlag = first;
    picture264.flags.is_reference = 1;
    picture264.idr_pic_id = groups;
    picture264.primary_pic_type = now264.primary_pic_type;
    picture264.frame_num = number;
    picture264.PicOrderCnt = now264.PicOrderCnt;
    picture264.pRefLists = &lists264;
    StdVideoEncodeH264SliceHeader slice264{};
    slice264.slice_type = first ? STD_VIDEO_H264_SLICE_TYPE_I : STD_VIDEO_H264_SLICE_TYPE_P;
    const VkVideoEncodeH264NaluSliceInfoKHR nalu264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_NALU_SLICE_INFO_KHR, nullptr, constant, &slice264};
    const VkVideoEncodeH264PictureInfoKHR codec264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR, nullptr, 1, &nalu264, &picture264, VK_FALSE};

    StdVideoEncodeH265ReferenceListsInfo lists265{};
    std::memset(lists265.RefPicList0, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(lists265.RefPicList0));
    std::memset(lists265.RefPicList1, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(lists265.RefPicList1));
    if (!first) lists265.RefPicList0[0] = uint8_t(from);
    StdVideoH265ShortTermRefPicSet before{}; // the picture before, alone
    before.num_negative_pics = !first;
    before.used_by_curr_pic_s0_flag = !first;
    StdVideoEncodeH265PictureInfo picture265{};
    picture265.flags.is_reference = picture265.flags.pic_output_flag = 1;
    picture265.flags.IrapPicFlag = first;
    picture265.pic_type = now265.pic_type;
    picture265.PicOrderCntVal = now265.PicOrderCntVal;
    picture265.pRefLists = &lists265;
    picture265.pShortTermRefPicSet = &before;
    StdVideoEncodeH265SliceSegmentHeader slice265{};
    slice265.flags.first_slice_segment_in_pic_flag = 1;
    slice265.flags.slice_sao_luma_flag = slice265.flags.slice_sao_chroma_flag =
        !!(limits.h265.stdSyntaxFlags & VK_VIDEO_ENCODE_H265_STD_SAMPLE_ADAPTIVE_OFFSET_ENABLED_FLAG_SET_BIT_KHR);
    slice265.flags.collocated_from_l0_flag = 1;
    slice265.slice_type = first ? STD_VIDEO_H265_SLICE_TYPE_I : STD_VIDEO_H265_SLICE_TYPE_P;
    slice265.MaxNumMergeCand = 5;
    const VkVideoEncodeH265NaluSliceSegmentInfoKHR nalu265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_NALU_SLICE_SEGMENT_INFO_KHR, nullptr, constant, &slice265};
    const VkVideoEncodeH265PictureInfoKHR codec265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PICTURE_INFO_KHR, nullptr, 1, &nalu265, &picture265};

    VkVideoEncodeInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR, hevc ? static_cast<const void *>(&codec265) : &codec264};
    info.dstBuffer = bits.buffer;
    info.dstBufferRange = bits.size;
    info.srcPictureResource = source;
    info.pSetupReferenceSlot = &setup;
    info.referenceSlotCount = !first;
    info.pReferenceSlots = first ? nullptr : &last;
    gpu.CmdEncodeVideoKHR(commands, &info);
    gpu.CmdEndQuery(commands, feedback, 0);
    const VkVideoEndCodingInfoKHR end{VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR};
    gpu.CmdEndVideoCodingKHR(commands, &end);
    gpu.barrier(commands, encoding, wrote, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    good(gpu.EndCommandBuffer(commands), "record an encoding");
    begun = true;
    gpu.submit(gpu.encode, commands, VK_NULL_HANDLE, 0, ready, value, done);
    const VkResult waited = gpu.WaitForFences(gpu.device.device, 1, &done, VK_TRUE, 10000000000ull);
    if (waited == VK_TIMEOUT) fail("the encoder did not answer for ten seconds");
    good(waited, "wait for the encoder");
    good(gpu.ResetFences(gpu.device.device, 1, &done), "fence");

    // 32-bit results: with 64 NVIDIA 620.85.02 puts the bytes in the upper half of the first.
    struct { uint32_t offset, bytes; int32_t status; } told{};
    good(gpu.GetQueryPoolResults(gpu.device.device, feedback, 0, 1, sizeof(told), &told, sizeof(told), VK_QUERY_RESULT_WITH_STATUS_BIT_KHR),
         "feedback of the encoder");
    if (told.status != VK_QUERY_RESULT_STATUS_COMPLETE_KHR || !told.bytes || uint64_t(told.offset) + told.bytes > bits.size)
        fail("the encoder gave no picture (status " + std::to_string(told.status) + ", " + std::to_string(told.bytes) + " bytes)");
    gpu.read(bits);
    out.insert(out.end(), bits.map + told.offset, bits.map + told.offset + told.bytes);
    ++number;
}
}

std::unique_ptr<RecorderEncoder> openVulkanEncoder(Gpu &gpu, const RecorderRequest &request, std::string &why)
{
    if (!gpu.encode || !gpu.GetPhysicalDeviceVideoCapabilitiesKHR || !gpu.CmdEncodeVideoKHR) {
        why = "the Vulkan driver has no video encoder for this card";
        return nullptr;
    }
    // The codec that was asked for, else H.264: it plays everywhere. The other one when that
    // does not take the size, or does not start. Then a smaller file.
    const bool first = request.codec == READY_RECORDING_HEVC;
    const auto add = [&](const std::string &reason) { if (why.find(reason) == std::string::npos) why += (why.empty() ? "" : ", ") + reason; };
    for (const bool exact : {true, false})
        for (const bool hevc : {first, !first}) {
            if (!(gpu.codecs & (hevc ? VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR : VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR))) continue;
            for (const bool high : {true, false}) {
                if (hevc && !high) break; // Main is the only profile of eight bits
                const std::string name = hevc ? "HEVC Main" : high ? "H.264 High" : "H.264 Main";
                auto profile = std::make_unique<Profile>(hevc, high);
                Limits limits;
                if (const VkResult asked = limits.ask(gpu, *profile, hevc)) { add(name + " refused (VkResult " + std::to_string(asked) + ")"); continue; }
                const auto &most = limits.video.maxCodedExtent;
                if (exact && (request.width > most.width || request.height > most.height)) break;
                try { return std::make_unique<VulkanEncoder>(gpu, request, hevc, high, std::move(profile), limits); }
                catch (const std::exception &error) { add(name + ": " + error.what()); }
            }
        }
    if (why.empty()) why = "the Vulkan driver encodes neither H.264 nor HEVC on this card";
    return nullptr;
}
