// SPDX-License-Identifier: GPL-3.0-only
// The recorder's own Vulkan device on the card, and small helpers over it.
#pragma once
#define VK_NO_PROTOTYPES
#include "ReadyDirectVulkanHandoff.h"
#include "ReadyScanoutPort.h"
#include <mutex>
#include <stdexcept>
#include <string>
#include <time.h>
#include <vector>

inline uint64_t uptime() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
template<class T> T aligned(T value, T step) { return (value + step - 1) / step * step; }
[[noreturn]] void fail(const std::string &what);
void good(VkResult result, const char *what);

#define READY_RECORDER_INSTANCE(X) X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) \
    X(GetPhysicalDeviceQueueFamilyProperties2) X(GetPhysicalDeviceMemoryProperties) X(EnumerateDeviceExtensionProperties) \
    X(CreateDevice) X(GetDeviceProcAddr)
#define READY_RECORDER_INSTANCE_VIDEO(X) X(GetPhysicalDeviceVideoCapabilitiesKHR) X(GetPhysicalDeviceVideoFormatPropertiesKHR) \
    X(GetPhysicalDeviceVideoEncodeQualityLevelPropertiesKHR)
#define READY_RECORDER_DEVICE(X) X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) X(QueueSubmit) X(CreateFence) X(DestroyFence) \
    X(WaitForFences) X(ResetFences) X(CreateSemaphore) X(DestroySemaphore) X(WaitSemaphores) X(CreateCommandPool) X(DestroyCommandPool) \
    X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdPipelineBarrier2) X(CreateBuffer) X(DestroyBuffer) \
    X(GetBufferMemoryRequirements) X(BindBufferMemory) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory) \
    X(CreateImageView) X(DestroyImageView) X(AllocateMemory) X(FreeMemory) X(MapMemory) X(InvalidateMappedMemoryRanges) \
    X(CmdCopyImage) X(CmdCopyBufferToImage) X(CreateQueryPool) X(DestroyQueryPool) X(CmdResetQueryPool) X(CmdBeginQuery) \
    X(CmdEndQuery) X(GetQueryPoolResults)
#define READY_RECORDER_DEVICE_COMPUTE(X) X(CreateShaderModule) X(DestroyShaderModule) X(CreateDescriptorSetLayout) \
    X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateComputePipelines) X(DestroyPipeline) \
    X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CmdBindPipeline) \
    X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdDispatch)
#define READY_RECORDER_DEVICE_VIDEO(X) X(CreateVideoSessionKHR) X(DestroyVideoSessionKHR) X(GetVideoSessionMemoryRequirementsKHR) \
    X(BindVideoSessionMemoryKHR) X(CreateVideoSessionParametersKHR) X(DestroyVideoSessionParametersKHR) \
    X(GetEncodedVideoSessionParametersKHR) X(CmdBeginVideoCodingKHR) X(CmdControlVideoCodingKHR) X(CmdEncodeVideoKHR) \
    X(CmdEndVideoCodingKHR) X(GetMemoryFdKHR)

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    uint8_t *map = nullptr; // when it was asked for
    bool coherent = true;
};
struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
};

// A queue of the card for one kind of work. Several can be the same one.
struct Lane {
    uint32_t family = UINT32_MAX;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    explicit operator bool() const { return queue; }
};

class Gpu {
public:
    ReadyScanoutPort port{};
    ReadyScanoutDevice device{}; // what the port takes
    void *client = nullptr;      // the driver library, for its other entry points
    std::string name;
    // `copy` is a queue that only copies: beside the game's work on NVIDIA, and absent on
    // Vega and Polaris. `compute` has no graphics where the card offers that.
    Lane compute, copy, encode;
    // A native compositor can borrow the same VkDevice for Vulkan
    // Video. Each family may offer a different subset of decoders.
    struct DecodeQueue {
        uint32_t family;
        VkVideoCodecOperationFlagsKHR operations;
        bool status;
        VkQueue queue{};
        uint32_t timestampValidBits{};
    };
    std::vector<DecodeQueue> decoders;
    std::mutex &submissionLock() { return turn; }
    VkVideoCodecOperationFlagsKHR codecs = 0; // of `encode`
    bool samplePlanes = false; // video plane sampling negotiated for the page compositor
    uint32_t computeTimestampBits = 0;
    float timestampPeriod = 0;
    bool buffersLeave = false; // memory can become a dma-buf

#define X(name) PFN_vk##name name = nullptr;
    READY_RECORDER_INSTANCE(X) READY_RECORDER_INSTANCE_VIDEO(X)
    READY_RECORDER_DEVICE(X) READY_RECORDER_DEVICE_COMPUTE(X) READY_RECORDER_DEVICE_VIDEO(X)
#undef X

    Gpu(const std::string &loader, const std::string &client, bool wantVideo = false);
    ~Gpu();
    Gpu(const Gpu &) = delete;

    enum Place { onCard, forReading /* by this process */, forWriting, asFile /* a dma-buf */ };
    Buffer buffer(VkDeviceSize size, VkBufferUsageFlags usage, Place place, const void *next = nullptr);
    void read(const Buffer &b) const; // before this process looks at what the card wrote
    // `info` with the rest filled in here: one level, one sample, two dimensions.
    Image image(VkImageCreateInfo info, VkImageUsageFlags viewUsage, VkImageViewType view);
    VkDeviceMemory memory(const VkMemoryRequirements &needs); // for what is neither
    void destroy(Buffer &b);
    void destroy(Image &i);

    VkCommandBuffer commands(const Lane &lane);
    void begin(VkCommandBuffer commands);
    // Signals `value` when done, after `after` has been reached.
    void submit(const Lane &lane, VkCommandBuffer commands, VkSemaphore timeline, uint64_t value,
                VkSemaphore wait = VK_NULL_HANDLE, uint64_t after = 0, VkFence fence = VK_NULL_HANDLE);
    // Already deduplicated timeline waits, one per producer. The caller
    // provides the earliest consumer stage for each semaphore.
    void submitAfter(const Lane &lane, VkCommandBuffer commands, VkSemaphore done, uint64_t value,
                     uint32_t count, const VkSemaphore *waits, const uint64_t *values,
                     const VkPipelineStageFlags *stages, VkFence fence = VK_NULL_HANDLE);
    VkSemaphore timeline();
    void reached(VkSemaphore timeline, uint64_t value); // waits, and fails when the card stands still
    void barrier(VkCommandBuffer commands, VkImage image, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 before,
                 VkAccessFlags2 written, VkPipelineStageFlags2 after, VkAccessFlags2 access,
                 uint32_t fromFamily = VK_QUEUE_FAMILY_IGNORED, uint32_t toFamily = VK_QUEUE_FAMILY_IGNORED);
    void barrier(VkCommandBuffer commands, VkPipelineStageFlags2 before, VkAccessFlags2 written, VkPipelineStageFlags2 after,
                 VkAccessFlags2 access);

private:
    ReadyDirectVulkanBackendV1 backend{};
    VkPhysicalDeviceMemoryProperties memories{};
    std::vector<uint32_t> families; // that share the pictures
    std::mutex turn; // two lanes can be one queue
    uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags wanted, VkMemoryPropertyFlags liked) const;
    void open();
    void start(bool wantVideo);
    void lane(Lane &lane, uint32_t family);
};
