// SPDX-License-Identifier: GPL-3.0-only
// H.264 through VA-API: AMD's VCE (Vega, Polaris), for which RADV has no Vulkan Video, and the
// second way to a VCN. Mesa's radeonsi VA driver runs in this process beside RADV
// (ReadyVaApi.h). The recorder's compute queue writes NV12 into linear buffers of RADV; the
// VA driver takes the same memory as dma-bufs, so nothing is copied. One IDR picture at the
// head of each group, then P pictures that refer to the one before.
#include "ReadyRecordingStream.h"
#include "ReadyVaApi.h"
#include "RecorderEncoder.h"
#include "RecorderVa.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>

namespace {
struct Functions {
#define X(result, name, arguments) result (*name) arguments = nullptr;
    READY_VA_FUNCTIONS(X)
#undef X
};

// A NAL unit, with its start code and the bytes against false start codes.
class Unit {
public:
    explicit Unit(uint8_t header) { u(header, 8); }
    void u(uint32_t value, unsigned count)
    {
        while (count--) {
            held = uint8_t(held << 1 | (value >> count & 1));
            if (++have == 8) { push(held); have = 0; }
        }
    }
    void ue(uint32_t value)
    {
        const unsigned size = 32 - unsigned(__builtin_clz(value + 1));
        u(0, size - 1);
        u(value + 1, size);
    }
    void se(int32_t value) { ue(value > 0 ? uint32_t(value) * 2 - 1 : uint32_t(-value) * 2); }
    // `closed`: with the end of its data. A slice header has none, its data follow.
    std::vector<uint8_t> done(uint32_t &bits, bool closed = true)
    {
        if (closed) { u(1, 1); while (have) u(0, 1); }
        bits = uint32_t(bytes.size() * 8 + have);
        if (have) { held = uint8_t(held << (8 - have)); push(held); }
        return bytes;
    }

private:
    std::vector<uint8_t> bytes{0, 0, 0, 1};
    unsigned have = 0, zeros = 0;
    uint8_t held = 0;
    void push(uint8_t byte)
    {
        if (zeros >= 2 && byte <= 3) { bytes.push_back(3); zeros = 0; }
        zeros = byte ? 0 : zeros + 1;
        bytes.push_back(byte);
    }
};

class VaEncoder final : public RecorderEncoder {
public:
    VaEncoder(Gpu &g, const RecorderRequest &wanted) : gpu(g), request(wanted)
    {
        try { open(); } catch (...) { close(); throw; }
    }
    ~VaEncoder() override { close(); }
    void attach(const Buffer (&pictures)[slots]) override { for (unsigned s = 0; s < slots; ++s) sources[s] = take(pictures[s]); }
    void prepare(VkCommandBuffer commands, unsigned slot) override
    {
        (void)slot; // the card's caches reach memory at the end of the submission, before `written`
        gpu.barrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                    VK_ACCESS_2_MEMORY_READ_BIT);
    }
    void encode(unsigned slot, VkSemaphore written, uint64_t value, bool key, std::vector<uint8_t> &out) override
    {
        gpu.reached(written, value);
        encode(sources[slot], key, out);
    }

private:
    Gpu &gpu;
    const RecorderRequest request;
    Functions va;
    VADisplay display = nullptr;
    int node = -1; // the display's file, a Linux descriptor
    ReadyVaDisplayCloseV1 closeFile = nullptr;
    VAProfile profile = VAProfileH264High;
    uint32_t mode = 0;
    VAConfigID config = VA_INVALID_ID;
    VAContextID context = VA_INVALID_ID;
    VASurfaceID sources[slots]{VA_INVALID_ID, VA_INVALID_ID, VA_INVALID_ID, VA_INVALID_ID}, references[2]{VA_INVALID_ID, VA_INVALID_ID};
    VABufferID coded = VA_INVALID_ID;
    unsigned level = 0;
    uint32_t number = 0; // of the picture in its group
    uint16_t groups = 0;

    void open();
    void close();
    void ok(VAStatus status, const char *what) const
    {
        if (status != VA_STATUS_SUCCESS) fail(std::string(what) + " (VA " + std::to_string(status) + ", " + va.vaErrorStr(status) + ")");
    }
    VASurfaceID take(const Buffer &picture);
    void encode(VASurfaceID source, bool key, std::vector<uint8_t> &out);
    void sets(std::vector<uint8_t> &sps, uint32_t &spsBits, std::vector<uint8_t> &pps, uint32_t &ppsBits) const;
};

void VaEncoder::open()
{
    const auto find = reinterpret_cast<ReadyVaSymbolV1>(dlsym(gpu.client, READY_VA_SYMBOL));
    const auto show = reinterpret_cast<ReadyVaDisplayV1>(dlsym(gpu.client, READY_VA_DISPLAY));
    closeFile = reinterpret_cast<ReadyVaDisplayCloseV1>(dlsym(gpu.client, READY_VA_DISPLAY_CLOSE));
    if (!find || !show || !closeFile) fail("this driver library has no VA-API");
#define X(result, name, arguments) if (!(va.name = reinterpret_cast<decltype(va.name)>(find(#name)))) fail("missing " #name);
    READY_VA_FUNCTIONS(X)
#undef X
    display = show(&node);
    if (!display) fail("the card's render node does not open for VA-API");
    int major = 0, minor = 0;
    const VAStatus status = va.vaInitialize(display, &major, &minor);
    if (status != VA_STATUS_SUCCESS) { display = nullptr; ok(status, "start the VA driver"); }

    VAConfigAttrib limits[] = {{VAConfigAttribRTFormat, 0}, {VAConfigAttribRateControl, 0}, {VAConfigAttribEncPackedHeaders, 0},
                               {VAConfigAttribMaxPictureWidth, 0}, {VAConfigAttribMaxPictureHeight, 0}};
    const auto has = [&](VAProfile p) {
        profile = p;
        return va.vaGetConfigAttributes(display, p, VAEntrypointEncSlice, limits, 5) == VA_STATUS_SUCCESS &&
            limits[0].value != VA_ATTRIB_NOT_SUPPORTED && limits[0].value & VA_RT_FORMAT_YUV420;
    };
    if (!has(VAProfileH264High) && !has(VAProfileH264Main)) fail("the VA driver has no H.264 encoder for this card");
    for (auto &l : limits) if (l.value == VA_ATTRIB_NOT_SUPPORTED) l.value = 0;
    const uint32_t headers = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE | VA_ENC_PACKED_HEADER_SLICE;
    if ((limits[2].value & headers) != headers) fail("the VA encoder does not take this program's parameter sets");
    mode = limits[1].value & VA_RC_VBR ? VA_RC_VBR : limits[1].value & VA_RC_CBR ? VA_RC_CBR : VA_RC_CQP;
    VAConfigAttrib chosen[] = {{VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420}, {VAConfigAttribRateControl, mode}, {VAConfigAttribEncPackedHeaders, headers}};
    ok(va.vaCreateConfig(display, profile, VAEntrypointEncSlice, chosen, 3, &config), "configure the VA encoder");

    codec = READY_RECORDING_H264;
    name = std::string("VA-API ") + (profile == VAProfileH264High ? "H.264 High" : "H.264 Main");
    uint32_t width = request.width, height = request.height, leastX = 0, leastY = 0, stepX = 16, stepY = 16;
    withinLimit(width, height, limits[3].value ? limits[3].value : 4096, limits[4].value ? limits[4].value : 2304);
    unsigned count = 0;
    if (va.vaQuerySurfaceAttributes(display, config, nullptr, &count) == VA_STATUS_SUCCESS && count) {
        std::vector<VASurfaceAttrib> all(count);
        if (va.vaQuerySurfaceAttributes(display, config, all.data(), &count) == VA_STATUS_SUCCESS)
            for (unsigned i = 0; i < count; ++i) {
                const auto had = uint32_t(all[i].value.value.i);
                if (all[i].type == VASurfaceAttribMinWidth) leastX = had;
                if (all[i].type == VASurfaceAttribMinHeight) leastY = had;
                if (all[i].type == VASurfaceAttribAlignmentSize) { stepX = std::max(16u, 1u << (had & 15)); stepY = std::max(16u, 1u << (had >> 4 & 15)); }
            }
    }
    planes = {width, height, aligned(std::max(width, leastX), stepX), aligned(std::max(height, leastY), stepY), 0, 0, Gpu::asFile};
    planes.pitch = aligned(planes.codedWidth, 256u);
    planes.rows = planes.codedHeight;
    bitrate = request.bitrate ? request.bitrate : automaticBitrate({codec, width, height, 0, request.interval, request.refresh}, codec);
    level = h264Level(width, height, request.rate(), mode == VA_RC_VBR ? bitrate / 2 * 3 : bitrate);

    ok(va.vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, planes.codedWidth, planes.codedHeight, references, 2, nullptr, 0), "pictures of reference");
    ok(va.vaCreateContext(display, config, int(planes.codedWidth), int(planes.codedHeight), VA_PROGRESSIVE, references, 2, &context), "encoding context");
    // The samples and what goes with samples that are written as they are.
    ok(va.vaCreateBuffer(display, context, VAEncCodedBufferType, std::max(1u << 20, planes.codedWidth * planes.codedHeight * 2 + 4096), 1, nullptr, &coded),
       "memory for the encoded picture");

    // One picture that nobody sees. It shows that the card's memory reaches the encoder, and
    // gives the parameter sets: the driver writes its own, with what the card really does.
    if (!gpu.buffersLeave || !gpu.GetMemoryFdKHR) fail("the Vulkan driver does not share memory");
    Buffer trial = gpu.buffer(planes.bytes(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Gpu::asFile);
    VASurfaceID seen = VA_INVALID_ID;
    std::vector<uint8_t> nothing;
    try { seen = take(trial); encode(seen, true, nothing); }
    catch (...) { if (seen != VA_INVALID_ID) va.vaDestroySurfaces(display, &seen, 1); gpu.destroy(trial); throw; }
    va.vaDestroySurfaces(display, &seen, 1);
    gpu.destroy(trial);
    number = 0;
    uint32_t saysWidth = 0, saysHeight = 0;
    if (!describedSize(codec, parameters, saysWidth, saysHeight) || saysWidth != width || saysHeight != height)
        fail("the VA encoder's parameter sets describe " + std::to_string(saysWidth) + "x" + std::to_string(saysHeight) + " instead of " +
             std::to_string(width) + "x" + std::to_string(height));
    std::fprintf(stderr, "READY_RECORDER encoder=\"%s\" size=%ux%u coded=%ux%u bitrate=%u rate_control=%#x of %#x driver=\"%s\"\n", name.c_str(), width,
                 height, planes.codedWidth, planes.codedHeight, bitrate, mode, limits[1].value, va.vaQueryVendorString(display));
}

void VaEncoder::close()
{
    if (display) {
        if (coded != VA_INVALID_ID) va.vaDestroyBuffer(display, coded);
        if (context != VA_INVALID_ID) va.vaDestroyContext(display, context);
        for (auto &s : sources) if (s != VA_INVALID_ID) va.vaDestroySurfaces(display, &s, 1);
        if (references[0] != VA_INVALID_ID) va.vaDestroySurfaces(display, references, 2);
        if (config != VA_INVALID_ID) va.vaDestroyConfig(display, config);
        va.vaTerminate(display);
    }
    if (node >= 0) closeFile(node);
}

VASurfaceID VaEncoder::take(const Buffer &picture)
{
    VkMemoryGetFdInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr, picture.memory, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    int file = -1; // a Linux descriptor, like everything that both drivers speak of
    good(gpu.GetMemoryFdKHR(gpu.device.device, &info, &file), "share a picture with the encoder");
    VADRMPRIMESurfaceDescriptor shape{};
    shape.fourcc = VA_FOURCC_NV12;
    shape.width = planes.codedWidth;
    shape.height = planes.codedHeight;
    shape.num_objects = 1;
    shape.objects[0].fd = file;
    shape.objects[0].size = uint32_t(planes.bytes());
    shape.objects[0].drm_format_modifier = 0; // linear
    shape.num_layers = 1;
    shape.layers[0].drm_format = VA_FOURCC_NV12; // DRM's name is the same
    shape.layers[0].num_planes = 2;
    shape.layers[0].offset[1] = planes.pitch * planes.rows;
    shape.layers[0].pitch[0] = shape.layers[0].pitch[1] = planes.pitch;
    VASurfaceAttrib attributes[2]{};
    attributes[0].type = VASurfaceAttribMemoryType;
    attributes[1].type = VASurfaceAttribExternalBufferDescriptor;
    attributes[0].flags = attributes[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attributes[0].value.type = VAGenericValueTypeInteger;
    attributes[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    attributes[1].value.type = VAGenericValueTypePointer;
    attributes[1].value.value.p = &shape;
    VASurfaceID made = VA_INVALID_ID;
    const VAStatus status = va.vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, planes.codedWidth, planes.codedHeight, &made, 1, attributes, 2);
    closeFile(file); // the surface holds the memory
    ok(status, "give a picture to the VA encoder");
    return made;
}

// High or Main, one reference, BT.709 with limited range. The driver reads these, changes what
// its encoder does not do, and writes them itself.
void VaEncoder::sets(std::vector<uint8_t> &sps, uint32_t &spsBits, std::vector<uint8_t> &pps, uint32_t &ppsBits) const
{
    const bool high = profile == VAProfileH264High;
    const uint32_t right = (planes.codedWidth - planes.width) / 2, bottom = (planes.codedHeight - planes.height) / 2;
    Unit s(0x67);
    s.u(high ? 100 : 77, 8);
    s.u(high ? 0 : 0x40, 8);
    s.u(level, 8);
    s.ue(0);
    if (high) { s.ue(1); s.ue(0); s.ue(0); s.u(0, 2); }
    s.ue(12); // log2_max_frame_num - 4
    s.ue(0);  // pictures in order, numbered
    s.ue(12); // log2_max_pic_order_cnt_lsb - 4
    s.ue(1);  // one reference
    s.u(0, 1);
    s.ue(planes.codedWidth / 16 - 1);
    s.ue(planes.codedHeight / 16 - 1);
    s.u(3, 2); // whole pictures, direct_8x8_inference
    s.u(right || bottom, 1);
    if (right || bottom) { s.ue(0); s.ue(right); s.ue(0); s.ue(bottom); }
    s.u(1, 1); // VUI
    s.u(1, 1); s.u(1, 8); // square samples
    s.u(0, 1);
    s.u(1, 1); s.u(5, 3); s.u(0, 1); s.u(1, 1); s.u(1, 8); s.u(1, 8); s.u(1, 8);
    s.u(0, 5); // no place of chroma, timing, HRD twice, pic_struct
    s.u(1, 1); s.u(1, 1); s.ue(0); s.ue(0); s.ue(15); s.ue(15); s.ue(0); s.ue(1); // no picture waits for another
    sps = s.done(spsBits);
    Unit p(0x68);
    p.ue(0); p.ue(0);
    p.u(1, 1); // CABAC
    p.u(0, 1);
    p.ue(0); p.ue(0); p.ue(0);
    p.u(0, 3);
    p.se(0); p.se(0); p.se(0);
    p.u(1, 1); // the slices say how they are deblocked
    p.u(0, 2);
    if (high) { p.u(1, 1); p.u(0, 1); p.se(0); }
    pps = p.done(ppsBits);
}

void VaEncoder::encode(VASurfaceID source, bool key, std::vector<uint8_t> &out)
{
    if (key || number == 0) { number = 0; ++groups; }
    const bool first = number == 0;
    const VASurfaceID now = references[number & 1], last = references[~number & 1];
    const uint32_t macroblocks = planes.codedWidth / 16 * (planes.codedHeight / 16);
    std::vector<VABufferID> all;
    struct Free {
        VaEncoder &e;
        std::vector<VABufferID> &all;
        ~Free() { for (const auto b : all) e.va.vaDestroyBuffer(e.display, b); }
    } const freed{*this, all};
    const auto add = [&](VABufferType type, const void *data, size_t size) {
        VABufferID made = VA_INVALID_ID;
        ok(va.vaCreateBuffer(display, context, type, unsigned(size), 1, const_cast<void *>(data), &made), "describe a picture");
        all.push_back(made);
    };
    const auto misc = [&](VAEncMiscParameterType type, const auto &data) {
        struct { VAEncMiscParameterType type; std::remove_cvref_t<decltype(data)> data; } both{type, data};
        add(VAEncMiscParameterBufferType, &both, sizeof(both));
    };
    const auto packed = [&](uint32_t type, const std::vector<uint8_t> &bytes, uint32_t bits) {
        const VAEncPackedHeaderParameterBuffer about{type, bits, 1, {}};
        add(VAEncPackedHeaderParameterBufferType, &about, sizeof(about));
        add(VAEncPackedHeaderDataBufferType, bytes.data(), bytes.size());
    };
    const auto picture = [](VASurfaceID id, uint32_t frame) {
        return id == VA_INVALID_ID ? VAPictureH264{VA_INVALID_ID, 0, VA_PICTURE_H264_INVALID, 0, 0, {}} :
            VAPictureH264{id, frame, VA_PICTURE_H264_SHORT_TERM_REFERENCE, int32_t(2 * frame), int32_t(2 * frame), {}};
    };

    if (first) {
        const uint32_t pictures = uint32_t(std::max(1.0, request.rate() * double(request.group) / 1e9 + 0.5));
        VAEncSequenceParameterBufferH264 sequence{};
        sequence.level_idc = uint8_t(level);
        sequence.intra_period = sequence.intra_idr_period = pictures; // usual: the groups are counted in time
        sequence.ip_period = 1;
        sequence.bits_per_second = bitrate;
        sequence.max_num_ref_frames = 1;
        sequence.picture_width_in_mbs = uint16_t(planes.codedWidth / 16);
        sequence.picture_height_in_mbs = uint16_t(planes.codedHeight / 16);
        sequence.seq_fields.bits.chroma_format_idc = sequence.seq_fields.bits.frame_mbs_only_flag = sequence.seq_fields.bits.direct_8x8_inference_flag = 1;
        sequence.seq_fields.bits.log2_max_frame_num_minus4 = sequence.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 12;
        sequence.frame_crop_right_offset = (planes.codedWidth - planes.width) / 2;
        sequence.frame_crop_bottom_offset = (planes.codedHeight - planes.height) / 2;
        sequence.frame_cropping_flag = sequence.frame_crop_right_offset || sequence.frame_crop_bottom_offset;
        add(VAEncSequenceParameterBufferType, &sequence, sizeof(sequence));
        // At most one and a half times the rate, two thirds of that on average.
        VAEncMiscParameterRateControl rate{};
        rate.bits_per_second = mode == VA_RC_VBR ? bitrate / 2 * 3 : bitrate;
        rate.target_percentage = mode == VA_RC_VBR ? 67 : 100;
        rate.window_size = 1000;
        rate.rc_flags.bits.disable_frame_skip = rate.rc_flags.bits.disable_bit_stuffing = 1;
        if (mode != VA_RC_CQP) misc(VAEncMiscParameterTypeRateControl, rate);
        VAEncMiscParameterFrameRate speed{};
        speed.framerate = 100u << 16 | uint32_t(std::min(request.rate(), 655.0) * 100 + 0.5);
        misc(VAEncMiscParameterTypeFrameRate, speed);
        // radeonsi: 1 is balanced; bit 0 with nothing else but adaptive quantization (bit 4) is
        // its fast preset, for more than what a VCE does balanced (about 1080p at 120).
        const bool heavy = double(planes.width) * planes.height * request.rate() > 1920.0 * 1080 * 125;
        misc(VAEncMiscParameterTypeQualityLevel, VAEncMiscParameterBufferQualityLevel{heavy ? 0x11u : 1u, {}});
    }

    VAEncPictureParameterBufferH264 about{};
    about.CurrPic = picture(now, number);
    for (auto &r : about.ReferenceFrames) r = picture(VA_INVALID_ID, 0);
    if (!first) about.ReferenceFrames[0] = picture(last, number - 1);
    about.coded_buf = coded;
    about.frame_num = uint16_t(number);
    about.pic_init_qp = 26;
    about.pic_fields.bits.idr_pic_flag = first;
    about.pic_fields.bits.reference_pic_flag = 1;
    about.pic_fields.bits.entropy_coding_mode_flag = 1;
    about.pic_fields.bits.transform_8x8_mode_flag = profile == VAProfileH264High;
    about.pic_fields.bits.deblocking_filter_control_present_flag = 1;
    add(VAEncPictureParameterBufferType, &about, sizeof(about));

    std::vector<uint8_t> bytes, more;
    uint32_t bits = 0, moreBits = 0;
    if (first) {
        sets(bytes, bits, more, moreBits);
        packed(VAEncPackedHeaderSequence, bytes, bits);
        packed(VAEncPackedHeaderPicture, more, moreBits);
    }
    Unit slice(first ? 0x65 : 0x41);
    slice.ue(0);
    slice.ue(first ? 7 : 5);
    slice.ue(0);
    slice.u(number & 0xffff, 16);
    if (first) slice.ue(groups & 1);
    slice.u(2 * number & 0xffff, 16);
    if (!first) slice.u(0, 2);        // one reference, in the usual order
    slice.u(0, first ? 2 : 1);        // marked in the usual way
    if (!first) slice.ue(0);          // cabac_init_idc
    slice.se(0);
    slice.ue(0); slice.se(0); slice.se(0); // deblocked
    bytes = slice.done(bits, false);
    packed(VAEncPackedHeaderSlice, bytes, bits);
    VAEncSliceParameterBufferH264 one{};
    one.num_macroblocks = macroblocks;
    one.macroblock_info = VA_INVALID_ID;
    one.slice_type = first ? 2 : 0;
    one.idr_pic_id = groups & 1;
    one.pic_order_cnt_lsb = uint16_t(2 * number);
    for (auto &r : one.RefPicList0) r = picture(VA_INVALID_ID, 0);
    for (auto &r : one.RefPicList1) r = picture(VA_INVALID_ID, 0);
    if (!first) one.RefPicList0[0] = about.ReferenceFrames[0];
    add(VAEncSliceParameterBufferType, &one, sizeof(one));

    ok(va.vaBeginPicture(display, context, source), "begin a picture");
    const VAStatus given = va.vaRenderPicture(display, context, all.data(), int(all.size()));
    const VAStatus ended = va.vaEndPicture(display, context); // also after a refusal
    ok(given, "give a picture to the encoder");
    ok(ended, "encode a picture");
    ok(va.vaSyncSurface(display, source), "wait for the encoder");
    void *mapped = nullptr;
    ok(va.vaMapBuffer(display, coded, &mapped), "read the encoded picture");
    std::vector<uint8_t> described;
    const size_t had = out.size();
    uint32_t bad = 0;
    for (auto *part = static_cast<const VACodedBufferSegment *>(mapped); part; part = static_cast<const VACodedBufferSegment *>(part->next)) {
        const auto *from = static_cast<const uint8_t *>(part->buf);
        bad |= part->status & (VA_CODED_BUF_STATUS_SLICE_OVERFLOW_MASK | VA_CODED_BUF_STATUS_BAD_BITSTREAM);
        if (!from || part->size < 5) continue;
        const uint8_t type = from[from[2] == 1 ? 3 : 4] & 31;
        auto &to = first && (type == 7 || type == 8) ? described : out;
        to.insert(to.end(), from, from + part->size);
    }
    va.vaUnmapBuffer(display, coded);
    if (bad || out.size() == had) fail("the encoder gave no picture (status " + std::to_string(bad) + ")");
    if (first) {
        if (parameters.empty()) parameters = described;
        else if (parameters != described) fail("the encoder changed its parameter sets");
    }
    if (++number == 0x10000) number = 0;
}
}

std::unique_ptr<RecorderEncoder> openVaEncoder(Gpu &gpu, const RecorderRequest &request, std::string &why)
{
    const auto load = reinterpret_cast<ReadyVaOpenV1>(dlsym(gpu.client, READY_VA_OPEN));
    if (!load || load()) {
        why = "no VA-API libraries for this card";
        return nullptr;
    }
    return std::make_unique<VaEncoder>(gpu, request);
}
