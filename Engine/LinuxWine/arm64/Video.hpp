// SPDX-License-Identifier: GPL-3.0-only
// Hardware video for the browser: pictures in the card's memory and the
// decoders that fill them. The wire is in ../vulkan/ReadyLinuxVideo.h.
#pragma once
#include "../vulkan/ReadyLinuxFeatures.hpp"
#include "../vulkan/ReadyLinuxVideo.h"
#include "../vulkan/ReadyLinuxVulkan.hpp"
#include "VideoStream.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>

namespace ready_video {
// How long work of milliseconds may take, in ns, before the decoder is given up.
constexpr uint64_t patience = 10'000'000'000;

#define READY_VIDEO_FUNCTIONS(X) \
    X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) X(AllocateMemory) X(FreeMemory) \
    X(MapMemory) X(FlushMappedMemoryRanges) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory) \
    X(GetImageSubresourceLayout) X(CreateImageView) X(DestroyImageView) X(CreateCommandPool) X(DestroyCommandPool) \
    X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(CreateFence) X(DestroyFence) X(WaitForFences) \
    X(ResetFences) X(CreateSemaphore) X(DestroySemaphore) X(QueueSubmit) X(QueueWaitIdle) X(CmdPipelineBarrier) \
    X(CmdCopyBuffer) X(CmdCopyImageToBuffer) X(CmdCopyBufferToImage) X(InvalidateMappedMemoryRanges) X(CreateShaderModule) X(DestroyShaderModule) X(CreateDescriptorSetLayout) \
    X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateComputePipelines) \
    X(DestroyPipeline) X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
    X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdDispatch)
// Present only when the driver has a video decode queue.
#define READY_VIDEO_CARD_FUNCTIONS(X) \
    X(CmdPipelineBarrier2) X(CreateVideoSessionKHR) X(DestroyVideoSessionKHR) X(GetVideoSessionMemoryRequirementsKHR) \
    X(BindVideoSessionMemoryKHR) X(CreateVideoSessionParametersKHR) X(DestroyVideoSessionParametersKHR) \
    X(CmdBeginVideoCodingKHR) X(CmdEndVideoCodingKHR) X(CmdControlVideoCodingKHR) X(CmdDecodeVideoKHR) \
    X(CreateQueryPool) X(DestroyQueryPool) X(GetQueryPoolResults) X(CmdResetQueryPool) X(CmdBeginQuery) X(CmdEndQuery)

// The broker's device. The graphics queue belongs to every client of it and
// its lock comes with it, the decode queue only to the decoders.
struct Device {
    VkInstance instance{};
    PFN_vkGetInstanceProcAddr get{};
    VkPhysicalDevice physical{};
    const ReadyLinuxTransfer *gpu{};
    std::mutex *queue{};
    uint32_t family = VK_QUEUE_FAMILY_IGNORED;
    VkVideoCodecOperationFlagsKHR operations = 0; // of that family, that the device enables
    bool status = false;                          // it can tell whether a decode went well
    VkQueue video{};
    std::mutex videoQueue;
    // Native resident sessions only. Shared by decode, presentation and
    // explicit readback. The guest keeps its previous submission protocol.
    VkSemaphore timeline{};
    PFN_vkWaitSemaphores waitTimeline{};
    uint64_t submitted = 0;
    std::atomic<bool> failed{false};
    bool samplePlanes = false;
    std::mutex results;
    bool timed = false;
    uint32_t operation = 0, decodeBits = 0, transferBits = 0;
    float timestampPeriod = 0;
    PFN_vkCmdWriteTimestamp timestamp{};
    static constexpr uint64_t timeout = 2'000'000'000;
    [[noreturn]] static void stalled(const char *where);
    std::vector<const char *> extensions; // the video extensions enabled on the device
    bool tiled = false; // VK_EXT_image_drm_format_modifier is enabled on it
    std::vector<uint64_t> modifiers; // of pages. Empty: they are linear
    PFN_vkGetImageDrmFormatModifierPropertiesEXT GetImageDrmFormatModifierPropertiesEXT{};
#define FIELD(name) PFN_vk##name name{};
    READY_VIDEO_FUNCTIONS(FIELD) READY_VIDEO_CARD_FUNCTIONS(FIELD)
#undef FIELD
    // Before the device exists: its decode queue and the extensions to enable.
    bool find(ReadyLinuxFeatures &, VkVideoCodecOperationFlagsKHR wanted = 0);
    bool load();
    VkPhysicalDeviceVideoDecodeVP9FeaturesKHR vp9{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR};
    uint32_t memory(uint32_t bits, VkMemoryPropertyFlags need, VkMemoryPropertyFlags without = 0) const;
};

// A query slot can be reused as soon as its result has been cached.
// Resolve prior submissions too: an invisible failed reference invalidates
// the following visible picture even if the driver reports that one as OK.
struct Completion {
    Device &device;
    const uint64_t value;
    const VkQueryPool queries;
    const unsigned index;
    VkQueryPool decodeTimes{}, transferTimes{};
    bool direct = false;
    using Clock = std::chrono::steady_clock;
    Clock::time_point submitted{};
    double cpuSubmit = 0;
    Completion(Device &d, VkQueryPool pool, unsigned i, std::shared_ptr<Completion> before)
        : device(d), value(++d.submitted), queries(pool), index(i), previous(std::move(before)) {}
    bool complete(bool teardown = false);

private:
    std::shared_ptr<Completion> previous;
    bool checked = false, success = false;
    bool check();
};

struct Buffer {
    Device &device;
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    uint8_t *map{};
    VkDeviceSize bytes = 0;
    bool coherent = false;
    explicit Buffer(Device &d) : device(d) {}
    ~Buffer();
    bool create(VkDeviceSize size, VkBufferUsageFlags usage, bool host, const void *next = nullptr);
    bool create(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags need, VkMemoryPropertyFlags without,
                const void *next = nullptr);
    bool flush() const;
};

// Memory of the card, laid out like the image that will import it: a decoded
// picture in NV12, a page that the browser draws in BGRA. It is linear, a buffer,
// or for a page an image with a modifier when the driver draws into no other.
struct Picture : Buffer {
    static constexpr VkFormat format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM; // of video
    std::shared_ptr<Completion> completion;
    // Separate decoder destination, retained by the picture. Never a DPB
    // image. The other path stores a device-local copy in Buffer.
    std::shared_ptr<void> surface;
    VkImage decoded{};
    VkImageView luma{}, chroma{};
    bool page = false;
    VkImage image{}; // instead of the buffer
    uint64_t modifier = 0;
    uint32_t width = 0, height = 0, types = 0;
    VkSubresourceLayout planes[2]{};
    using Buffer::Buffer;
    ~Picture();
    static bool supported(Device &, bool page = false);
    // What the driver draws pages in, for Device::modifiers. False: nothing.
    static bool drawable(Device &);
    bool create(uint32_t width, uint32_t height, bool page = false);

private:
    bool allocate(VkDeviceSize size);
};

// Copies on the graphics queue. The next use of a picture on that queue sees
// them. At most `depth` run at once, and each keeps its memory alive.
class Copies {
public:
    explicit Copies(Device &d) : device(d) {}
    ~Copies();
    bool create(bool enableConversion = true);
    // A native readback waits for the transfer fence, including its
    // device-to-host visibility barrier, rather than submitting again.
    bool completed() { return finish((next + depth - 1) % depth); }
    // Host memory with the layout of the picture, to fill and then upload().
    uint8_t *staging(const Picture &);
    bool upload(std::shared_ptr<Picture>, bool convert);
    bool copy(std::shared_ptr<Picture> from, std::shared_ptr<Picture> to);
    // record() writes the whole picture to the buffer it receives. `convert`
    // then changes its matrix (VideoMatrix.comp).
    bool run(std::shared_ptr<Picture> to, bool convert, const std::function<void(VkCommandBuffer, VkBuffer)> &record,
             VkSemaphore wait = VK_NULL_HANDLE, VkSemaphore signal = VK_NULL_HANDLE, std::shared_ptr<void> keep = {},
             uint64_t serial = 0, uint64_t waitValue = 0);

private:
    static constexpr unsigned depth = 4;
    struct Slot {
        VkCommandBuffer command{};
        VkDescriptorSet set{};
        VkFence fence{};
        bool busy = false;
        std::unique_ptr<Buffer> staging, middle;
        std::shared_ptr<void> picture, other;
    };
    Device &device;
    VkCommandPool pool{};
    VkDescriptorSetLayout bindings{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
    VkDescriptorPool descriptors{};
    Slot slots[depth];
    unsigned next = 0;
    bool ready() { return finish(next); }
    bool finish(unsigned index);
    bool createConversion();
    bool grow(std::unique_ptr<Buffer> &, VkDeviceSize, bool host);
    void matrix(Slot &, const Picture &);
};

struct Offer { uint32_t profile = 0, width = 0, height = 0; };

// H.264 is a native client of the card only, outside the Linux guest wire.
struct AVCFrame : Frame {
    StdVideoH264SequenceParameterSet sequence{};
    StdVideoH264PictureParameterSet parameters{};
    StdVideoDecodeH264PictureInfo picture{};
    std::span<const uint32_t> slices;
    std::span<const uint8_t> references;
};

struct HEVCFrame : Frame {
    const StdVideoH265VideoParameterSet *video{};
    const StdVideoH265SequenceParameterSet *sequence{};
    const StdVideoH265PictureParameterSet *parameters{};
    StdVideoDecodeH265PictureInfo picture{};
    std::array<uint8_t, 8> references{};
    uint8_t count = 0;
};

// One stream on one piece of hardware. start() at a key frame.
struct Decoder {
    virtual ~Decoder() = default;
    virtual const char *name() const = 0;
    // A caller handing out host pixels synchronously needs the decode
    // status now. The asynchronous guest pipeline checks it on reuse.
    virtual bool completed() { return true; }
    virtual bool decode(const HEVCFrame &, std::shared_ptr<Picture>) { return false; }
    virtual bool decode(const AVCFrame &, std::shared_ptr<Picture>) { return false; }
    virtual bool decode(const VP9Frame &, std::shared_ptr<Picture>, bool convert) = 0;
    virtual bool decode(const AV1Frame &, const AV1Stream &, std::shared_ptr<Picture>, bool convert) = 0;
};
// What each can decode is what its driver answers, never a list of cards.
std::vector<Offer> cardOffers(Device &);
std::unique_ptr<Decoder> openCardHEVC(Device &, Copies &, const HEVCFrame &);
std::unique_ptr<Decoder> openCardAVC(Device &, Copies &, const AVCFrame &);
std::unique_ptr<Decoder> openCard(Device &, Copies &, unsigned profile, uint32_t width, uint32_t height, bool grain,
                                  unsigned bitDepth = 8);
std::vector<Offer> macOffers();
std::unique_ptr<Decoder> openMac(Copies &, unsigned profile);

class Service {
public:
    explicit Service(std::unique_ptr<Device> device);
    ~Service();
    bool available() const { return !offers.empty(); }
    // {"offers":"vp9:card vp9:mac","card":120,"mac":0}, the pictures by decoder.
    std::string report() const;
    int32_t dispatch(uint64_t process, ReadyLinuxMessage &, const ReadyLinuxMemory &);
    ReadyLinuxVulkan::Import find(uint64_t picture);
    std::shared_ptr<Picture> picture(uint64_t id);
    // From now on the browser may ask for pictures to draw its pages in.
    bool enablePages();
    bool tiled() const { return device->tiled; }
    bool imports() const { return available() || pages; }
    // Lets go of old pictures. Called between requests of any kind.
    void collect();

private:
    using Clock = std::chrono::steady_clock;
    struct Stream;
    enum { Card, Mac, None };
    std::unique_ptr<Device> device;
    std::vector<Offer> offers;
    std::string names; // of the offers
    bool loaded = false, pages = false;
    std::array<std::atomic<unsigned>, None> frames {};
    std::array<std::atomic<int>, READY_VIDEO_PROFILE_END> hardware; // the first decoder to try
    int end = None; // and the first one not to
    std::mutex lock;
    std::unique_ptr<Copies> copies;
    struct Held { std::shared_ptr<Picture> picture; unsigned holders = 1; };
    std::map<uint64_t, Held> pictures;
    // A real dma-buf lives as long as its descriptors. A client may free its
    // pictures at a change of size with some of them still to be shown.
    struct Freed { uint64_t id; std::shared_ptr<Picture> picture; Clock::time_point end; };
    std::deque<Freed> freed;
    std::atomic<bool> old = false;
    std::map<uint64_t, std::shared_ptr<Stream>> streams;
    uint64_t owner = 0, last = 0;
    std::shared_ptr<Picture> named(uint64_t) const;
};
}
