// SPDX-License-Identifier: GPL-3.0-only
// Both the standalone host reader and the resident compositor use the
// OpenPCI decoder. Only the caller can choose another route on refusal.
#include "ReadyResidentDecoder.h"
#include "WebVideoProtocol.h"
#include "ReadyAVC.h"
#include "ReadyHEVC.h"
#include "../../Host/DirectVulkan/ReadyDirectVulkanLibraryProbe.h"
#include "../../LinuxWine/arm64/Video.hpp"
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <dlfcn.h>

namespace {
using namespace ready_video;

// A frame can outlive its stream. Keep just the Vulkan dispatch table
// and queue handles with it, never the codec's reference pool.
struct VideoResources {
    ReadyLinuxTransfer gpu{};
    Device device;
    ~VideoResources()
    {
        if (device.timeline) device.DestroySemaphore(gpu.device, device.timeline, nullptr);
    }
};

struct VideoSession {
    ReadyDirectVulkanBackendV1 backend{READY_DIRECT_VULKAN_BACKEND_VERSION, sizeof(backend)};
    std::shared_ptr<VideoResources> resources = std::make_shared<VideoResources>();
    ReadyLinuxTransfer &gpu = resources->gpu;
    Device &device = resources->device;
    std::mutex queue;
    bool resident = false;
    std::shared_ptr<Picture> published;
    PFN_vkDestroyInstance destroyInstance{};
    PFN_vkDestroyDevice destroyDevice{};
    std::unique_ptr<Copies> copies;
    std::unique_ptr<Decoder> decoder;
    explicit VideoSession(uint32_t operation) : op(operation) {}
    const uint32_t op;
    bool av1Stream() const { return op == web_video::decodeAV1 || op == web_video::decodeAV1High; }
    unsigned depth() const { return web_video::p010(op) ? 10 : 8; }
    size_t stride() const { return size_t(width) * (web_video::p010(op) ? 2 : 1); }
    ReadyAVCStream stream{};
    web_video::HEVCStream hevc;
    VP9Stream nine;
    AV1Stream one;
    std::array<bool, 8> showable{};
    uint32_t width{}, height{};
    // show_existing_frame can refer to any of eight pictures. Keep only the
    // eight references, four in-flight submissions, and a spare.
    std::array<std::shared_ptr<Picture>, 13> pictures;
    std::array<int, 8> kept;

    ~VideoSession()
    {
        decoder.reset();
        copies.reset();
        pictures.fill(nullptr);
        if (destroyDevice && gpu.device) destroyDevice(gpu.device, nullptr);
        if (destroyInstance && device.instance) destroyInstance(device.instance, nullptr);
        if (backend.release) backend.release(backend.context);
    }

    VkVideoCodecOperationFlagBitsKHR codec() const
    {
        if (op == web_video::decodeHEVC) return VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
        if (op == web_video::decodeH264) return VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
        return av1Stream() ? VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR : VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
    }

    bool attach(Gpu &owner, uint32_t w, uint32_t h)
    {
        const auto lane = std::find_if(owner.decoders.begin(), owner.decoders.end(),
            [&](const Gpu::DecodeQueue &q) { return q.queue && (q.operations & codec()); });
        if (lane == owner.decoders.end()) return false;
        resident = true;
        gpu.device = owner.device.device;
        gpu.resolve = owner.device.device_proc;
        gpu.queue = owner.compute.queue;
        gpu.family = owner.compute.family;
        owner.GetPhysicalDeviceMemoryProperties(owner.device.physical, &gpu.memory);
        device.instance = owner.device.instance;
        device.physical = owner.device.physical;
        device.get = owner.device.instance_proc;
        device.gpu = &gpu;
        device.queue = &owner.submissionLock();
        device.family = lane->family;
        device.operations = lane->operations;
        device.status = lane->status;
        device.video = lane->queue;
        device.samplePlanes = owner.samplePlanes;
        const char *timing = std::getenv("READY_RASTER_TIMING");
        if (timing && !std::strcmp(timing, "1")) {
            device.timed = true;
            device.operation = op;
            device.decodeBits = lane->timestampValidBits;
            device.transferBits = owner.computeTimestampBits;
            device.timestampPeriod = owner.timestampPeriod;
            if (device.timestampPeriod > 0)
                device.timestamp = reinterpret_cast<PFN_vkCmdWriteTimestamp>(gpu.resolve(gpu.device, "vkCmdWriteTimestamp"));
        }
        device.waitTimeline = owner.WaitSemaphores;
        device.DestroySemaphore = owner.DestroySemaphore;
        if (!device.waitTimeline) return false;
        device.timeline = owner.timeline();
        // No driver acquisition, instance/device creation or transfer of
        // their ownership. The original owner must outlive the frames.
        return configure(w, h);
    }

    bool open(const char *loader, const char *client, uint32_t w, uint32_t h)
    {
        // Keep both modules resident until the helper exits, including while
        // the driver joins its threads at process teardown.
        void *library = dlopen(loader, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        void *module = dlopen(client, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        if (!library || !module) return false;
        device.get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"));
        const auto acquire = reinterpret_cast<ReadyDirectVulkanAcquireBackendV1>(dlsym(module, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL));
        if (!device.get || !acquire || acquire(&backend) || !backend.release || !backend.icd_resolver ||
            backend.version != READY_DIRECT_VULKAN_BACKEND_VERSION || backend.size != sizeof(backend)) return false;
        const VkDirectDriverLoadingInfoLUNARG driver{VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_INFO_LUNARG, nullptr, 0, backend.icd_resolver};
        const VkDirectDriverLoadingListLUNARG list{VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_LIST_LUNARG, nullptr,
                                                   VK_DIRECT_DRIVER_LOADING_MODE_EXCLUSIVE_LUNARG, 1, &driver};
        const char *extension = VK_LUNARG_DIRECT_DRIVER_LOADING_EXTENSION_NAME;
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "Ready Web Video";
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, &list};
        info.pApplicationInfo = &app;
        info.enabledExtensionCount = 1;
        info.ppEnabledExtensionNames = &extension;
        const auto create = reinterpret_cast<PFN_vkCreateInstance>(device.get(nullptr, "vkCreateInstance"));
        if (!create || create(&info, nullptr, &device.instance)) return false;
        return start(w, h);
    }

    bool start(uint32_t w, uint32_t h)
    {
#define LOAD(name) const auto name = reinterpret_cast<PFN_vk##name>(device.get(device.instance, "vk" #name)); if (!name) return false
        LOAD(DestroyInstance);
        destroyInstance = DestroyInstance;
        LOAD(EnumeratePhysicalDevices);
        LOAD(GetPhysicalDeviceProperties);
        LOAD(GetPhysicalDeviceMemoryProperties);
        LOAD(GetPhysicalDeviceQueueFamilyProperties);
        LOAD(GetPhysicalDeviceFeatures2);
        LOAD(EnumerateDeviceExtensionProperties);
        LOAD(CreateDevice);
        LOAD(GetDeviceProcAddr);
#undef LOAD
        uint32_t count = 1;
        if (EnumeratePhysicalDevices(device.instance, &count, &device.physical) || count != 1) return false;
        VkPhysicalDeviceProperties props{};
        GetPhysicalDeviceProperties(device.physical, &props);
        if (props.vendorID != backend.vendor_id || props.deviceID != backend.device_id ||
            props.apiVersion < VK_API_VERSION_1_3) return false;
        GetPhysicalDeviceMemoryProperties(device.physical, &gpu.memory);
        GetPhysicalDeviceQueueFamilyProperties(device.physical, &count, nullptr);
        if (!count || count > 256) return false;
        std::vector<VkQueueFamilyProperties> families(count);
        GetPhysicalDeviceQueueFamilyProperties(device.physical, &count, families.data());
        while (gpu.family < count && !(families[gpu.family].queueFlags & VK_QUEUE_COMPUTE_BIT)) ++gpu.family;
        ReadyLinuxFeatures features;
        const auto wanted = codec();
        if (gpu.family >= count || !device.find(features, wanted) || !(device.operations & wanted))
            return false;
        device.gpu = &gpu;
        device.queue = &queue;
        const float priority = 1;
        const VkDeviceQueueCreateInfo queues[]{
            {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, gpu.family, 1, &priority},
            {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, device.family, 1, &priority}};
        VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        info.queueCreateInfoCount = gpu.family == device.family ? 1 : 2;
        info.pQueueCreateInfos = queues;
        info.enabledExtensionCount = uint32_t(device.extensions.size());
        info.ppEnabledExtensionNames = device.extensions.data();
        if (features.prepare(device.physical, EnumerateDeviceExtensionProperties, GetPhysicalDeviceFeatures2, info) ||
            !features.v13.synchronization2 || CreateDevice(device.physical, &info, nullptr, &gpu.device)) return false;
        gpu.resolve = GetDeviceProcAddr;
        destroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(gpu.resolve(gpu.device, "vkDestroyDevice"));
        const auto getQueue = reinterpret_cast<PFN_vkGetDeviceQueue>(gpu.resolve(gpu.device, "vkGetDeviceQueue"));
        if (!destroyDevice || !getQueue) return false;
        getQueue(gpu.device, gpu.family, 0, &gpu.queue);
        getQueue(gpu.device, device.family, 0, &device.video);
        return configure(w, h);
    }

    bool configure(uint32_t w, uint32_t h)
    {
        if (!gpu.queue || !device.video || !device.load()) return false;
        copies = std::make_unique<Copies>(device);
        if (!copies->create(false)) return false; // preserve the original color matrix
        if (op == web_video::decodeVP9 || op == web_video::decodeVP9High) {
            decoder = openCard(device, *copies, READY_VIDEO_VP9, w, h, false, depth());
            if (!decoder) return false;
        }
        width = w;
        height = h;
        kept.fill(-1);
        return true;
    }

    size_t bytes() const { return stride() * height * 3 / 2; }

    int nextPicture()
    {
        int slot = -1;
        for (int i = 0; i < int(pictures.size()); ++i) {
            if (std::find(kept.begin(), kept.end(), i) != kept.end()) continue;
            if (slot < 0) slot = i;
            if (!resident || pictures[i].use_count() <= 1) { slot = i; break; }
        }
        if (slot < 0) return -1;
        auto &picture = pictures[slot];
        // The compositor may still hold an older picture after the codec
        // has retired it. Detach that reference instead of overwriting it.
        if (resident && picture && picture.use_count() > 1) picture.reset();
        if (!picture) {
            if (resident) {
                picture = std::make_shared<Picture>(device);
                picture->bytes = aligned(bytes(), size_t(4));
            } else {
                // Prefer a cached CPU mapping for the copy into Ready's shared
                // transport. Discrete cards also expose uncached PCI apertures.
                picture = std::make_shared<Picture>(device);
                if (!picture->Buffer::create(bytes(), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0, nullptr)) {
                    picture = std::make_shared<Picture>(device);
                    if (!picture->Buffer::create(bytes(), VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) return -1;
                }
            }
            picture->width = width;
            picture->height = height;
            picture->planes[0].rowPitch = picture->planes[1].rowPitch = stride();
            picture->planes[1].offset = stride() * height;
        }
        return slot;
    }

    bool deliver(int slot, uint8_t *output)
    {
        if (slot < 0 || !pictures[slot]) return false;
        if (resident) {
            published = pictures[slot];
            return !published->map && !output && published->completion && !device.failed;
        }
        if (!copies->completed()) return false;
        const auto &picture = *pictures[slot];
        const VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, picture.memory, 0, VK_WHOLE_SIZE};
        if (!picture.coherent && device.InvalidateMappedMemoryRanges(gpu.device, 1, &range)) return false;
        std::memcpy(output, picture.map, bytes());
        return true;
    }

    bool frame(Bytes data, bool visible, uint8_t *output)
    {
        if (data.empty() || (data[0] & 0xf0) != (depth() == 10 ? 0x90 : 0x80)) return false;
        if (data[0] & 8) return visible && data.size() == 1 && deliver(kept[data[0] & 7], output);
        VP9Frame parsed;
        if (!nine.parse(data, parsed) || parsed.shown != visible || parsed.width != width || parsed.height != height ||
            parsed.depth != depth() || parsed.fullRange || !parsed.color.subsampling_x || !parsed.color.subsampling_y) return false;
        const int slot = nextPicture();
        if (slot < 0 || !decoder->decode(parsed, pictures[slot], false) || (!resident && !decoder->completed())) return false;
        for (unsigned i = 0; i < kept.size(); ++i) if ((parsed.refresh >> i) & 1) kept[i] = slot;
        return !visible || deliver(slot, output);
    }

    void resetDecoder()
    {
        decoder.reset();
        // A new sequence may change the output layout or profile. Held
        // frames keep their old allocation, independently of this pool.
        if (resident) pictures.fill(nullptr);
    }

    // One low-overhead AV1 temporal unit. The last picture is visible.
    // Parse the OBU boundaries before submitting any work. The codec parser
    // consumes the actual sequence, frame and tile headers.
    bool av1(Bytes data, uint8_t *output)
    {
        std::vector<AV1Stream::Part> parts;
        if (!AV1Stream::split(data, parts)) return false;
        for (const auto &part : parts) {
            const bool visible = &part == &parts.back();
            if (part.repeat >= 0)
                return visible && !one.timed() && !one.sequence().flags.frame_id_numbers_present_flag &&
                    showable[part.repeat] && deliver(kept[part.repeat], output);
            AV1Frame parsed;
            if (!one.parse(data, part.tile, parsed) || parsed.shown != visible || parsed.width != width || parsed.height != height ||
                parsed.depth != depth() || parsed.fullRange || one.sequence().seq_profile != STD_VIDEO_AV1_PROFILE_MAIN ||
                one.sequence().flags.enable_superres || one.color().flags.mono_chrome ||
                !one.color().subsampling_x || !one.color().subsampling_y) return false;
            if (!decoder || parsed.sequenceChanged) {
                if (!parsed.key) return false;
                resetDecoder();
                decoder = openCard(device, *copies, READY_VIDEO_AV1, width, height, one.sequence().flags.film_grain_params_present, depth());
                if (!decoder) return false;
                kept.fill(-1);
                showable.fill(false);
            }
            const int slot = nextPicture();
            if (slot < 0 || !decoder->decode(parsed, one, pictures[slot], false) || (!resident && !decoder->completed())) return false;
            for (unsigned i = 0; i < kept.size(); ++i) if ((parsed.refresh >> i) & 1) {
                kept[i] = slot;
                // Showing a stored key picture would reset all AV1 references.
                // That operation needs a decoder-state transition, not just pixels.
                showable[i] = parsed.showable && !parsed.key;
            }
            if (visible) return deliver(slot, output);
        }
        return false;
    }

    bool h264(Bytes data, uint8_t *output)
    {
        ReadyAVCAccess access{};
        if (!ready_web_avc(&stream, data.data(), data.size(), width, height, &access)) return false;
        AVCFrame frame{};
        frame.sequence = access.sequence;
        frame.parameters = access.parameters;
        frame.picture = access.picture;
        frame.data = data.subspan(access.start, access.length);
        frame.width = (frame.sequence.pic_width_in_mbs_minus1 + 1) * 16;
        frame.height = (frame.sequence.pic_height_in_map_units_minus1 + 1) * 16;
        frame.references = {access.references, access.count};
        frame.slices = {access.offsets, access.slices};
        frame.refresh = access.refresh;
        frame.intra = frame.key = access.picture.flags.IdrPicFlag;
        if (frame.key) {
            resetDecoder();
            decoder = openCardAVC(device, *copies, frame);
        }
        const int slot = nextPicture();
        return decoder && slot >= 0 && decoder->decode(frame, pictures[slot]) && (resident || decoder->completed()) && deliver(slot, output);
    }

    // One visible picture per compressed sample. A VP9 superframe may
    // prepend hidden references. Check the complete index before decoding.
    bool packet(Bytes data, uint8_t *output)
    {
        if (av1Stream()) return av1(data, output);
        if (op == web_video::decodeH264) return h264(data, output);
        if (op == web_video::decodeHEVC) {
            HEVCFrame frame;
            if (!hevc.parse(data, width, height, frame)) return false;
            if (frame.key) {
                resetDecoder();
                decoder = openCardHEVC(device, *copies, frame);
            }
            const int slot = nextPicture();
            return decoder && slot >= 0 && decoder->decode(frame, pictures[slot]) && (resident || decoder->completed()) && deliver(slot, output);
        }
        const uint8_t marker = data.back();
        const size_t count = (marker & 7) + 1, stride = ((marker >> 3) & 3) + 1;
        const size_t index = 2 + count * stride;
        if ((marker & 0xe0) != 0xc0 || data.size() <= index || data[data.size() - index] != marker)
            return frame(data, true, output);
        const size_t end = data.size() - index;
        size_t pos = end + 1, start = 0;
        std::array<Bytes, 8> frames;
        for (size_t i = 0; i < count; ++i) {
            size_t n = 0;
            for (size_t j = 0; j < stride; ++j) n |= size_t(data[pos++]) << (8 * j);
            if (!n || n > end - start) return false;
            frames[i] = data.subspan(start, n);
            start += n;
        }
        if (start != end) return false;
        for (size_t i = 0; i < count; ++i) if (!frame(frames[i], i + 1 == count, output)) return false;
        return true;
    }
};

// Explicitly release before the driver modules tear down their globals.
std::unique_ptr<VideoSession> session;
}

void ready_web_close_decoder()
{
    session.reset();
}

int ready_web_decode(uint32_t operation, const char *loader, const char *client, uint32_t width, uint32_t height,
                     const uint8_t *input, size_t length, uint8_t *output, size_t capacity)
{
    if ((operation != web_video::decodeVP9 && operation != web_video::decodeAV1 && operation != web_video::decodeH264 &&
         !web_video::p010(operation)) ||
        !loader || !client || !input || !output || !length || length > web_video::maxBytes ||
        !width || !height || ((width | height) & 1) || width > 4096 || height > 2560 ||
        size_t(width) * height * 3 / (web_video::p010(operation) ? 1 : 2) > capacity) return 1;
    // The helper services a single serial stream and exits on any error.
    if (!session) {
        auto fresh = std::make_unique<VideoSession>(operation);
        if (!fresh->open(loader, client, width, height)) return 2;
        session = std::move(fresh);
    }
    return session->op == operation && session->width == width && session->height == height && session->packet({input, length}, output) ? 0 : 3;
}

struct ReadyResidentFrame::Storage {
    std::shared_ptr<VideoResources> resources;
    std::shared_ptr<ready_video::Picture> picture;
    size_t size;
};

struct ReadyResidentDecoder::Stream {
    Gpu &owner;
    std::unique_ptr<VideoSession> session;
    explicit Stream(Gpu &gpu) : owner(gpu) {}
};

ReadyResidentDecoder::ReadyResidentDecoder(Gpu &owner) : state(std::make_unique<Stream>(owner)) {}
ReadyResidentDecoder::~ReadyResidentDecoder() = default;

std::shared_ptr<ReadyResidentFrame> ReadyResidentDecoder::submit(uint32_t op, uint32_t width, uint32_t height,
                                                               const uint8_t *data, size_t size)
{
    auto &current = state->session;
    if (!data || size > web_video::maxBytes || op == web_video::encodeH264 ||
        !web_video::Request{op, width, height, 0, 0, uint32_t(size)}.valid()) {
        current.reset();
        return nullptr;
    }
    if (!current || current->op != op || current->width != width || current->height != height) {
        current.reset();
        auto fresh = std::make_unique<VideoSession>(op);
        if (!fresh->attach(state->owner, width, height)) return nullptr;
        current = std::move(fresh);
    }
    if (!current->packet({data, size}, nullptr) || !current->published) {
        current.reset();
        return nullptr;
    }
    auto frame = std::make_shared<ReadyResidentFrame>();
    frame->buffer = current->published->buffer;
    frame->ready = current->device.timeline;
    frame->value = current->published->completion->value;
    frame->luma = current->published->luma;
    frame->chroma = current->published->chroma;
    frame->byteCount = current->bytes();
    frame->width = width;
    frame->height = height;
    frame->pitch = uint32_t(current->stride());
    frame->chromaOffset = frame->pitch * height;
    frame->p010 = web_video::p010(op);
    frame->keep = std::make_shared<ReadyResidentFrame::Storage>(
        ReadyResidentFrame::Storage{current->resources, std::move(current->published), frame->byteCount});
    return frame;
}

bool ReadyResidentFrame::complete() const
{
    return keep && keep->picture->completion && keep->picture->completion->complete();
}

bool ReadyResidentFrame::readback(uint8_t *out, size_t capacity) const
{
    // An explicit read is the only path that allocates host-visible
    // pixel storage. It remains valid even when the stream has closed.
    if (!keep || !out || capacity < keep->size || !complete()) return false;
    auto &device = keep->resources->device;
    const auto &source = keep->picture;
    auto staging = std::make_shared<ready_video::Picture>(device);
    if (!staging->Buffer::create(source->bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) return false;
    staging->width = source->width;
    staging->height = source->height;
    ready_video::Copies transfer(device);
    if (!transfer.create(false)) return false;
    if (source->decoded) {
        // Queue ordering and both transitions cover concurrent compositor
        // submissions. The image is sampled again in its original layout.
        auto read = [&](VkCommandBuffer commands, VkBuffer target) {
            VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            barrier.image = source->decoded;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            device.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                      0, 0, nullptr, 0, nullptr, 1, &barrier);
            const VkBufferImageCopy planes[] = {
                {0, width, 0, {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1}, {}, {width, height, 1}},
                {chromaOffset, width / 2, 0, {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1}, {}, {width / 2, height / 2, 1}}
            };
            device.CmdCopyImageToBuffer(commands, source->decoded, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, 2, planes);
            std::swap(barrier.oldLayout, barrier.newLayout);
            std::swap(barrier.srcAccessMask, barrier.dstAccessMask);
            device.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                      0, 0, nullptr, 0, nullptr, 1, &barrier);
        };
        // Even when this is the first use of the image on the compute
        // queue, the wait imports writes from the video queue on-device.
        if (!transfer.run(staging, false, read, ready, VK_NULL_HANDLE, {}, 0, value)) return false;
    } else if (!transfer.copy(source, staging)) return false;
    if (!transfer.completed()) return false;
    const VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, staging->memory, 0, VK_WHOLE_SIZE};
    if (!staging->coherent && device.InvalidateMappedMemoryRanges(device.gpu->device, 1, &range)) return false;
    std::memcpy(out, staging->map, keep->size);
    return true;
}
