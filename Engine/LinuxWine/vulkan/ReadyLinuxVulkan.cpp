// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyLinuxVulkan.hpp"
#include "../../Host/DirectVulkan/ReadyVulkanUploads.h"
#include "../../Host/DirectVulkan/ReadyAutoPresent.h"
#include "../../Host/DirectVulkan/ReadyLinuxMailbox.hpp"
#include "ReadyLinuxFeatures.hpp"
#include "ReadyLinuxMappedMemory.hpp"
#include "ReadyLinuxWait.hpp"
#include "ReadyLinuxWrites.hpp"
#include "ReadyVkCommands.h"
#include "ReadyLinuxProfile.hpp"
#include <optional>

#include <algorithm>
#include <array>
#include <cstddef>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {
// Vulkan structs in the 64-bit Linux and Darwin ABIs have the same scalar
// layout. Copy and validate each pointer-bearing field before driver entry.
struct Invalid { VkResult result; int line; };
#define REQUIRE(expr, code) do { if (!(expr)) throw Invalid{code, __LINE__}; } while (0)
#define VALID(expr) REQUIRE(expr, VK_ERROR_VALIDATION_FAILED_EXT)
#define SUPPORTED(expr) REQUIRE(expr, VK_ERROR_FEATURE_NOT_PRESENT)
#define NAME(n) #n,
const char *const names[] = {"AllocationSize", READY_VK_COMMANDS(NAME)};
#undef NAME
static_assert(sizeof(void *) == 8 && sizeof(VkImage) == 8 && std::size(names) == RVK_Count);

struct Arguments {
    const ReadyLinuxMemory &access;
    uint64_t *a;
    std::unique_lock<std::mutex> &gate;
    std::vector<std::unique_ptr<uint8_t[]>> blocks;
    size_t available = 64u << 20;
    // Private to this dispatch, including across a wait which drops the gate.
    // Addresses never move and are discarded before returning to the guest.
    alignas(std::max_align_t) uint8_t scratch[2048];
    size_t cursor;
    ready_linux::Costs *cost;

    Arguments(const ReadyLinuxMemory &memory, uint64_t *values, std::unique_lock<std::mutex> &lock, bool reuse, ready_linux::Costs *sample)
        : access(memory), a(values), gate(lock), cursor(reuse ? 0 : sizeof(scratch)), cost(sample) {}

    template<typename T>
    T *temporary(size_t bytes) {
        static_assert(alignof(T) <= alignof(std::max_align_t));
        const auto start = (cursor + alignof(T) - 1) & ~(alignof(T) - 1);
        if (start <= sizeof(scratch) && bytes <= sizeof(scratch) - start) {
            cursor = start + bytes;
            return reinterpret_cast<T *>(scratch + start);
        }
        if (cost) ++cost->heap;
        auto data = std::make_unique<uint8_t[]>(bytes);
        auto *result = reinterpret_cast<T *>(data.get());
        blocks.push_back(std::move(data));
        return result;
    }

    int read(uint64_t guest, void *target, size_t bytes) const {
        if (cost) { ++cost->copies; cost->bytes += bytes; }
        ready_linux::Timer timer(cost ? &cost->copyTime : nullptr);
        return access.read(guest, target, bytes);
    }
    int write(uint64_t guest, const void *source, size_t bytes) const {
        if (cost) { ++cost->copies; cost->bytes += bytes; }
        ready_linux::Timer timer(cost ? &cost->copyTime : nullptr);
        return access.write(guest, source, bytes);
    }

    template<typename T>
    T *copy(uint64_t guest, size_t count = 1) {
        if (!count) return nullptr;
        VALID(guest && count <= available / sizeof(T));
        size_t bytes = count * sizeof(T);
        available -= bytes;
        auto *result = temporary<T>(bytes);
        VALID(!read(guest, result, bytes));
        return result;
    }

    template<typename T>
    T *copy(const T *guest, size_t count = 1) {
        return copy<T>(reinterpret_cast<uintptr_t>(guest), count);
    }

    const char *string(const char *guest) {
        constexpr size_t limit = 256;
        VALID(guest && available >= limit);
        available -= limit;
        auto *result = temporary<char>(limit);
        std::memset(result, 0, limit);
        VALID(access.string(reinterpret_cast<uintptr_t>(guest), result, limit) >= 0);
        return result;
    }

    // A name that only informs: one that cannot be read, or is too long, is none.
    std::string label(const char *guest) const {
        char text[256] = {};
        if (!guest || !access.string || access.string(reinterpret_cast<uintptr_t>(guest), text, sizeof(text)) < 0) return {};
        text[sizeof(text) - 1] = 0;
        return text;
    }

    template<typename T>
    T *infos(uint64_t guest, VkStructureType kind, uint32_t count = 1) {
        VALID(count <= 65536);
        auto *values = copy<T>(guest, count);
        for (uint32_t i = 0; i < count; ++i) {
            VALID(values[i].sType == kind);
            SUPPORTED(!values[i].pNext);
        }
        return values;
    }

    template<typename T>
    T *optional(const T *guest, VkStructureType kind) {
        return guest ? infos<T>(reinterpret_cast<uintptr_t>(guest), kind) : nullptr;
    }

    template<typename T>
    T *structure(uint64_t guest, VkStructureType kind) {
        T *value = copy<T>(guest);
        VALID(value->sType == kind);
        return value;
    }

    // Returned by a decoder that has used a structure without passing it on.
    static inline VkBaseOutStructure ignored{};

    // Whitelist the scalar input extensions used by the enabled profile.
    // Special cases with handles or data pointers must translate them here.
    template<typename F>
    const void *inputChain(const void *start, F decode) {
        const auto *current = static_cast<const VkBaseInStructure *>(start);
        VkBaseOutStructure *head = nullptr;
        unsigned depth = 0;
        while (current) {
            VALID(++depth <= 64);
            const auto *header = copy(current);
            void *item = decode(header->sType, uintptr_t(current));
            if (item == &ignored) {
                current = header->pNext;
                continue;
            }
            if (!item) {
                std::fprintf(stderr, "READY_LINUX_VK unsupported input type=%u\n", unsigned(header->sType));
                throw Invalid{VK_ERROR_FEATURE_NOT_PRESENT, __LINE__};
            }
            auto *next = static_cast<VkBaseOutStructure *>(item);
            VALID(next->sType == header->sType);
            next->pNext = head;
            head = next;
            current = header->pNext;
        }
        return head;
    }

    template<typename T>
    void put(uint64_t address, const T &value) const {
        VALID(address && !write(address, &value, sizeof(value)));
    }
};

// VK_KHR_maintenance5 permits this scalar extension on buffers and
// buffer views. DXVK 3.1.1 uses it even with legacy texel descriptors.
const void *bufferUsageChain(Arguments &args, const void *start)
{
    return args.inputChain(start, [&](VkStructureType type, uint64_t input) -> void * {
        if (type == VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR)
            return args.copy<VkBufferUsageFlags2CreateInfoKHR>(input);
        return nullptr;
    });
}

// The guest's queue families: 0 does everything, 1 only copies and is there where the
// owner has such a queue.
uint32_t familyCount(const ReadyLinuxTransfer &gpu) { return gpu.copyFamily == VK_QUEUE_FAMILY_IGNORED ? 1 : 2; }
uint32_t nativeFamily(const ReadyLinuxTransfer &gpu, uint64_t index)
{
    SUPPORTED(index < familyCount(gpu));
    return index ? gpu.copyFamily : gpu.family;
}

// What both queues use at the same time names both families. Everything else names none.
template<typename Info>
void sharing(Arguments &args, const ReadyLinuxTransfer &gpu, Info &info, VkSharingMode mode)
{
    if (mode == VK_SHARING_MODE_EXCLUSIVE) {
        info.queueFamilyIndexCount = 0;
        info.pQueueFamilyIndices = nullptr;
        return;
    }
    SUPPORTED(mode == VK_SHARING_MODE_CONCURRENT && familyCount(gpu) == 2 && info.queueFamilyIndexCount == 2);
    auto *families = args.copy(info.pQueueFamilyIndices, 2);
    VALID(families[0] != families[1]);
    for (unsigned i = 0; i < 2; ++i) families[i] = nativeFamily(gpu, families[i]);
    info.pQueueFamilyIndices = families;
}

VkBufferCreateInfo *bufferInfo(Arguments &args, const ReadyLinuxTransfer &gpu, uint64_t address)
{
    auto *info = args.structure<VkBufferCreateInfo>(address, VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    SUPPORTED(!info->flags);
    sharing(args, gpu, *info, info->sharingMode);
    info->pNext = bufferUsageChain(args, info->pNext);
    return info;
}

// Memory that comes from the owner holds a decoded picture or a page of the
// browser. A decoded picture is linear, which is the one DRM format modifier
// that the guest sees for it. A page has the driver's own when `tiled`: NVIDIA's
// cannot draw into linear images. The number of planes, 0 for a format that is
// never shared.
constexpr uint32_t planesOf(VkFormat format)
{
    return format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM ? 2 :
        format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB ? 1 : 0;
}
struct Planes {
    bool tiled = false; // whether the device takes other modifiers than linear
    uint32_t told = 0; // their number
    uint64_t modifier = 0;
    VkSubresourceLayout layout[2]{}; // as the importing guest was told
};

VkImageCreateInfo *imageInfo(Arguments &args, const ReadyLinuxTransfer &gpu, uint64_t address, Planes *planes = nullptr)
{
    auto *info = args.structure<VkImageCreateInfo>(address, VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    SUPPORTED(!(info->flags & (VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_PROTECTED_BIT)));
    sharing(args, gpu, *info, info->sharingMode);
    info->pNext = args.inputChain(info->pNext, [&](VkStructureType type, uint64_t input) -> void * {
        if (type == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
            auto *list = args.copy<VkImageFormatListCreateInfo>(input);
            list->pViewFormats = args.copy(list->pViewFormats, list->viewFormatCount);
            return list;
        }
        if (type == VK_STRUCTURE_TYPE_IMAGE_STENCIL_USAGE_CREATE_INFO) return args.copy<VkImageStencilUsageCreateInfo>(input);
        if (planes && type == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO) {
            SUPPORTED(args.copy<VkExternalMemoryImageCreateInfo>(input)->handleTypes ==
                      VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
            return &Arguments::ignored;
        }
        if (planes && type == VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT) {
            auto *layout = args.copy<VkImageDrmFormatModifierExplicitCreateInfoEXT>(input);
            const auto count = planesOf(info->format);
            VALID((!layout->drmFormatModifier || (planes->tiled && count == 1)) && count &&
                  layout->drmFormatModifierPlaneCount == count && !planes->told);
            planes->told = count;
            planes->modifier = layout->drmFormatModifier;
            layout->pPlaneLayouts = args.copy(layout->pPlaneLayouts, count);
            std::copy_n(layout->pPlaneLayouts, count, planes->layout);
            if (planes->modifier) return layout;
            return &Arguments::ignored;
        }
        return nullptr;
    });
    if (planes && info->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
        VALID(planes->told);
        if (!planes->modifier) info->tiling = VK_IMAGE_TILING_LINEAR;
        // Round the video size to whole chroma pairs for 4:2:0.
        if (planes->told == 2) {
            info->extent.width += info->extent.width & 1;
            info->extent.height += info->extent.height & 1;
        }
    }
    return info;
}

struct Recording {
    uint64_t serial = 0;
    // The pool is a stable map node. Its children are retired before it is erased.
    const uint64_t *poolReset = nullptr;
    VkCommandBufferUsageFlags usage = 0;
    VkResult error = VK_SUCCESS;
    bool executable = false;
    bool consumed = false;
    // A non-simultaneous secondary can belong to just one primary recording.
    uint64_t primary = 0;
    std::map<uint64_t, uint64_t> secondaries; // guest ID -> recording serial
    // The inherited scope of a secondary, or the current scope of a primary.
    enum Scope { Outside, RenderPass, Dynamic } scope = Outside;
    uint64_t framebuffer = 0;
    uint32_t subpass = 0;
    VkRenderingFlags renderingFlags = 0;
    uint32_t viewMask = 0, colors = 0;
    bool acceptsSecondaries = false;
};

// Never consume a one-time recording on a failed decode, sync or driver submit.
// The dispatch gate stays held until the queue owner returns.
struct Submission {
    std::vector<Recording *> oneTime;
    bool accepted = false;

    void include(Recording &record) {
        VALID(record.executable && !record.consumed);
        if (record.usage & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) {
            oneTime.push_back(&record);
            record.consumed = true;
        }
    }
    ~Submission() {
        if (!accepted) for (auto *record : oneTime) record->consumed = false;
    }
};

struct Resource {
    VkObjectType kind;
    uintptr_t native;
    uint64_t parent = 0;
    uint64_t bytes = 0;
    VkMemoryPropertyFlags flags = 0;
    void *mapped = nullptr;
    uint64_t guest = 0, offset = 0, length = 0;
    ReadyLinuxMappedMemory mirror;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint64_t binding = 0;
    ReadyLinuxWrites writes;
    bool physical = false;
    bool shared = false;
    uint32_t users = 0;          // pipelines in the making that need it
    bool copies = false;         // a command pool, or a buffer from it, for the queue that only copies
    bool secondary = false;
    bool resettable = false;     // individual resets allowed by this pool
    bool timeline = false;       // a semaphore that requires values in legacy submits
    uint32_t subpasses = 0;      // render pass
    uint64_t resetThrough = 0;   // pool reset invalidates all its recordings through this serial
    std::unique_ptr<Recording> recording;
    std::shared_ptr<void> lease; // memory of the owner, imported
    Planes planes;               // what an image expects of it
};

struct Chain {
    VkExtent2D extent{};
    VkFormat format{};
    uint64_t surface{};
    std::vector<uint64_t> images, memory;
    std::vector<bool> acquired;
    std::shared_ptr<void> scanout;
    ReadyLinuxVulkan::ScanoutAccess access;
    uint32_t displayed = UINT32_MAX;
    bool retired = false;
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR; // what Ready does with it (ReadyAutoPresent.h)
};

constexpr VkExtensionProperties importing[] = {
    {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_SPEC_VERSION},
    {VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_SPEC_VERSION},
    {VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, 1},
    {VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME, VK_EXT_QUEUE_FAMILY_FOREIGN_SPEC_VERSION},
};

// The mode of the chain whose present is running, on the thread that runs it.
thread_local VkPresentModeKHR presenting = VK_PRESENT_MODE_FIFO_KHR;

template<typename T>
VkResult enumerate(Arguments &args, uint64_t length, uint64_t output, const T *items, uint32_t total)
{
    if (!output) {
        args.put(length, total);
        return VK_SUCCESS;
    }
    const uint32_t count = std::min(*args.copy<uint32_t>(length), total);
    if (count) VALID(!args.write(output, items, sizeof(T) * count));
    args.put(length, count);
    return count == total ? VK_SUCCESS : VK_INCOMPLETE;
}

template<typename H> VkObjectType kind();
#define TYPE(H, tag) template<> VkObjectType kind<Vk##H>() { return VK_OBJECT_TYPE_##tag; }
TYPE(Buffer, BUFFER)
TYPE(BufferView, BUFFER_VIEW)
TYPE(Image, IMAGE)
TYPE(ImageView, IMAGE_VIEW)
TYPE(DeviceMemory, DEVICE_MEMORY)
TYPE(Fence, FENCE)
TYPE(Event, EVENT)
TYPE(Sampler, SAMPLER)
TYPE(SamplerYcbcrConversion, SAMPLER_YCBCR_CONVERSION)
TYPE(PipelineCache, PIPELINE_CACHE)
TYPE(QueryPool, QUERY_POOL)
TYPE(DescriptorSetLayout, DESCRIPTOR_SET_LAYOUT)
TYPE(DescriptorPool, DESCRIPTOR_POOL)
TYPE(DescriptorSet, DESCRIPTOR_SET)
TYPE(DescriptorUpdateTemplate, DESCRIPTOR_UPDATE_TEMPLATE)
TYPE(Semaphore, SEMAPHORE)
TYPE(ShaderModule, SHADER_MODULE)
TYPE(RenderPass, RENDER_PASS)
TYPE(PipelineLayout, PIPELINE_LAYOUT)
TYPE(Pipeline, PIPELINE)
TYPE(Framebuffer, FRAMEBUFFER)
TYPE(CommandPool, COMMAND_POOL)
TYPE(CommandBuffer, COMMAND_BUFFER)
#undef TYPE
}

#define DEVICE(fn) this->entry<PFN_##fn>(deviceFns.fn, #fn, gpu.resolve, gpu.device)
#define INSTANCE(fn) this->entry<PFN_##fn>(instanceFns.fn, #fn, get, instance)
struct ReadyLinuxVulkan::State {
    // Borrowed. With `open` they change, but never while the guest has a device.
    VkInstance instance;
    PFN_vkGetInstanceProcAddr get;
    VkPhysicalDevice physical;
    ReadyLinuxTransfer gpu;
    QueueOwner ownerQueue;
    std::unique_ptr<ready_linux::Totals> totals;
    ready_linux::Costs *active = nullptr;

    template<typename Work> int32_t queue(Work work) {
        auto *sample = active;
        if (!sample) return ownerQueue(std::move(work));
        const auto started = ready_linux::now(), previous = sample->ownerWork;
        const auto result = ownerQueue([&] {
            ready_linux::Timer timer(&sample->ownerWork);
            return work();
        });
        sample->ownerWait += (ready_linux::now() - started) - (sample->ownerWork - previous);
        return result;
    }

    template<typename Work> VkResult waitDriver(Arguments &args, uint64_t timeout, Work work) {
        // The resolver already captured its per-call timer. Other dispatches
        // can use the State while readyLinuxWait releases the mutex.
        ready_linux::Scope suspended(active, nullptr);
        return readyLinuxWait(args.gate, timeout, cancelled, work);
    }

    // A driver can take tens of milliseconds for a pipeline. Vulkan lets the other threads of the
    // guest draw and present meanwhile, so the lock is free until it ends. What the pipeline is made
    // of stays that long, also if the guest breaks the rules and destroys it.
    template<typename Work> VkResult build(Arguments &args, const std::vector<uint64_t> &uses, Work work) {
        for (const auto id : uses) ++objects.at(id).users;
        ++builds;
        ready_linux::Scope suspended(active, nullptr);
        struct Relock {
            State &state;
            std::unique_lock<std::mutex> &gate;
            const std::vector<uint64_t> &uses;
            ~Relock() {
                gate.lock();
                for (const auto id : uses) --state.objects.at(id).users;
                --state.builds;
                state.built.notify_all();
            }
        };
        args.gate.unlock();
        Relock restore{*this, args.gate, uses};
        return work();
    }
    // Before the device goes away.
    void settle(Arguments &args) {
        ready_linux::Scope suspended(active, nullptr);
        built.wait(args.gate, [&] { return !builds; });
    }
    // Before OBJECT does. Vulkan lets the guest destroy nothing, and vkd3d-proton does that all the time.
    void settle(Arguments &args, uint64_t object) {
        if (!object) return;
        ready_linux::Scope suspended(active, nullptr);
        built.wait(args.gate, [&] {
            const auto it = objects.find(object);
            return it == objects.end() || !it->second.users;
        });
    }
    std::condition_variable built;
    unsigned builds = 0;
    Present present;
    const ReadyLinuxFeatures *profile;
    ReadyLinuxSnapshot snapshot;
    std::function<bool()> cancelled;
    ReadyLinuxGuard mappingGuard;
    Scanout scanout;
    const ReadyPresentationPolicy policy = scanout ? ready_linux_kms_policy() : ready_presentation_policy();
    const bool canTear;        // the output can show a frame before the refresh
    const bool allowImmediate;
    const bool allowMailbox;
    const int lowLatency = ready_low_latency_mode();
    const bool planeFormat;
    std::shared_ptr<void> retainedScanout;
    VkImageLayout backingLayout(VkImageLayout layout) const {
        // The direct display owner handles layout transitions for the Qt fallback.
        return !scanout && layout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
            ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : layout;
    }
    Alias alias;
    uint64_t sharedBytes = 0, stagedBytes = 0;
    uint32_t sharedMaps = 0, stagedMaps = 0;
    // What a shared view covers. An allocation of a unified GPU owns the rest of its last page,
    // and so does the guest's mapping. Otherwise only whole pages are shared.
    uint64_t pages(uint64_t bytes) const { return gpu.unified && bytes <= UINT64_MAX - 4095 ? (bytes + 4095) & ~uint64_t(4095) : bytes; }
    void detach(Resource &block) {
        if (!block.shared) return;
        // Never retire a driver mapping while the guest can still write it.
        REQUIRE(alias(block.guest, pages(block.length), block.mapped, 0), VK_ERROR_MEMORY_MAP_FAILED);
        block.shared = false;
    }
    std::set<uint64_t> surfaces;
    std::map<uint64_t, Chain> chains;
    uint64_t displayedChain = 0;
    // Qt can keep sampling a frame while DXGI replaces the guest swapchain.
    // Its two handles leave the guest object table immediately.
    VkImage retainedImage = VK_NULL_HANDLE;
    VkDeviceMemory retainedMemory = VK_NULL_HANDLE;
    std::mutex lock;
    Stats stats{};
    struct PoolMiss { uint64_t pool, layout; };
    std::map<std::thread::id, PoolMiss> poolRetries;
    static bool poolMiss(int32_t code) {
        return code == VK_ERROR_OUT_OF_POOL_MEMORY || code == VK_ERROR_FRAGMENTED_POOL;
    }
    const bool trace = std::getenv("READY_DISPLAY_LIBRARY_LINUX_VK_TRACE") != nullptr;
    unsigned traceCount = 0;
    uint64_t readbackTotal = 0, readbackCompared = 0;
    bool physicalAddressing = false;
    std::map<uint64_t, Resource> objects;
    std::set<uint64_t> staged; // ordinary coherent mappings without a shared view
    std::map<VkDeviceMemory, uint64_t> sourceMaps; // private transfer sources, native handle -> guest ID
    uint64_t sourceBytes = 0, sourceReads = 0;
    std::map<uint64_t, std::vector<VkDescriptorUpdateTemplateEntry>> templates;
    uint64_t last = 0x10000;
    struct Instance { uint64_t card; Application application; };
    std::map<uint64_t, Instance> instances;
    uint64_t deviceID = 0, queueID = 0, copyID = 0; // copyID: only where the guest asked for that queue
    Open open;
    std::optional<Application> opened; // whom the native instance is for
    const Instance &owner(uint64_t card) const {
        const auto it = std::find_if(instances.begin(), instances.end(), [card](const auto &entry) { return entry.second.card == card; });
        VALID(card && it != instances.end());
        return it->second;
    }
    // Before a question to the driver about this physical device. While the guest has a
    // device, that one's instance answers: there is only one of each.
    const Instance &ask(uint64_t card) {
        const auto &who = owner(card);
        if (open && !deviceID && !(opened && *opened == who.application)) connect(who.application, false);
        return who;
    }
    void connect(const Application &application, bool device) {
        Native native;
        opened.reset();
        const auto status = VkResult(queue([&] { return open(application, device, native); }));
        instance = native.instance;
        if (native.resolve) get = native.resolve;
        physical = native.physical;
        gpu = native.gpu;
        profile = native.features;
        // The entries of the old device and what it was seen to do ended with it.
        instanceFns = {};
        deviceFns = {};
        descriptorSizes.clear();
        physicalAddressing = false;
        REQUIRE(status == VK_SUCCESS, status);
        opened = application;
    }
    uint64_t lastRecording = 0;

    State(VkInstance i, PFN_vkGetInstanceProcAddr g, VkPhysicalDevice p, const ReadyLinuxTransfer &d,
          QueueOwner q, Present show, const ReadyLinuxFeatures *features, ReadyLinuxSnapshot read,
          std::function<bool()> stop, ReadyLinuxGuard guard, Alias share, Scanout direct, bool immediate, bool bgra)
        : instance(i), get(g), physical(p), gpu(d), ownerQueue(std::move(q)), present(std::move(show)), profile(features),
          snapshot(read), cancelled(std::move(stop)), mappingGuard(guard), scanout(std::move(direct)),
          // Automatic: every mode, so that the game can say whether it wants VSync.
          canTear(immediate),
          allowImmediate(policy.mode == READY_MODE_AUTO || (immediate && policy.mode == READY_MODE_IMMEDIATE)),
          allowMailbox((policy.mode == READY_MODE_AUTO || (policy.mode == READY_MODE_MAILBOX &&
                        policy.async_mode != READY_ASYNC_OFF && policy.flight != 1)) &&
                       (!scanout || policy.images != 2)), planeFormat(bgra), alias(share) {
        const auto value = std::getenv("READY_LINUX_VK_PROFILE");
        if (value && !std::strcmp(value, "1")) totals = std::make_unique<ready_linux::Totals>();
    }

    // A State borrows its native handles. They stay the same while the guest has a
    // device, and connect() clears these tables with them. Children and later sessions
    // have separate tables. Resolve lazily under the dispatch gate, before
    // unlocking for a fence wait. Never cache a failed lookup.
    struct Functions {
#define SLOT(name) PFN_vkVoidFunction vk##name = nullptr;
        READY_VK_COMMANDS(SLOT)
        SLOT(GetDeviceImageSubresourceLayoutKHR)
        SLOT(GetImageSubresourceLayout2KHR)
        SLOT(CmdBindIndexBuffer2KHR)
        SLOT(CmdBindDescriptorSets2KHR)
        SLOT(CmdPushConstants2KHR)
        SLOT(CmdPushDescriptorSetKHR)
#undef SLOT
    } deviceFns, instanceFns;

    static bool enabled(const char *feature) {
        const auto mode = std::getenv("READY_LINUX_VK_MODE");
        return !mode || !std::strcmp(mode, "fast") || !std::strcmp(mode, feature) ||
               (!std::strcmp(mode, "both") && std::strcmp(feature, "scalar"));
    }
    const bool cache = enabled("cache");
    const bool reuse = enabled("scratch");
    const bool scalarDraw = enabled("scalar");

    template<typename F, typename Resolver, typename Handle>
    ready_linux::Function<F> entry(PFN_vkVoidFunction &slot, const char *name, Resolver resolve, Handle handle) {
        if (slot) return {reinterpret_cast<F>(slot), active};
        if (active) ++active->resolutions;
        ready_linux::Timer timer(active ? &active->resolveTime : nullptr);
        auto fn = resolve(handle, name);
        REQUIRE(fn, VK_ERROR_EXTENSION_NOT_PRESENT);
        if (cache) slot = fn;
        return {reinterpret_cast<F>(fn), active};
    }

    template<typename H> Resource &object(uint64_t id) {
        if (active) ++active->translations;
        ready_linux::Timer timer(active ? &active->translateTime : nullptr);
        auto i = objects.find(id);
        VALID(i != objects.end() && i->second.kind == kind<H>());
        return i->second;
    }
    VkBuffer readBuffer(uint64_t id) {
        return reinterpret_cast<VkBuffer>(object<VkBuffer>(id).native);
    }
    void bindBuffer(uint64_t id, uint64_t allocation, uint64_t offset) {
        auto &buffer = object<VkBuffer>(id);
        auto &block = object<VkDeviceMemory>(allocation);
        VALID(!block.parent && offset <= block.bytes && buffer.bytes <= block.bytes - offset);
        if (buffer.writes.end || buffer.binding) block.writes.all();
        if (buffer.binding && buffer.binding != allocation) object<VkDeviceMemory>(buffer.binding).writes.all();
        buffer.binding = allocation;
        buffer.offset = offset;
    }
    void markWrite(Resource &buffer, uint64_t offset, uint64_t length) {
        if (!buffer.binding) { buffer.writes.all(); return; }
        object<VkDeviceMemory>(buffer.binding).writes.include(buffer.offset, buffer.bytes, offset, length);
    }
    VkBuffer writeBuffer(uint64_t id, uint64_t offset, uint64_t length) {
        auto &buffer = object<VkBuffer>(id);
        markWrite(buffer, offset, length);
        return reinterpret_cast<VkBuffer>(buffer.native);
    }
    template<class Copy>
    VkBuffer copyDestination(uint64_t id, const Copy *regions, size_t count) {
        auto &buffer = object<VkBuffer>(id);
        for (size_t i = 0; i < count; ++i) markWrite(buffer, regions[i].dstOffset, regions[i].size);
        return reinterpret_cast<VkBuffer>(buffer.native);
    }
    template<class Copy>
    VkBuffer imageDestination(uint64_t id, uint64_t source, const Copy *regions, size_t count) {
        auto &buffer = object<VkBuffer>(id);
        const auto format = object<VkImage>(source).format;
        for (size_t i = 0; i < count; ++i)
            markWrite(buffer, regions[i].bufferOffset, ReadyLinuxWrites::imageBytes(format, regions[i]));
        return reinterpret_cast<VkBuffer>(buffer.native);
    }
    template<typename H> H native(uint64_t id) {
        auto &resource = object<H>(id);
        // All buffer uses are potential writes by default. This includes
        // descriptors, texel views, transform feedback and new commands.
        // Use readBuffer only for calls known never to write that buffer.
        if constexpr (std::is_same_v<H, VkBuffer>) markWrite(resource, 0, VK_WHOLE_SIZE);
        if constexpr (std::is_same_v<H, VkCommandBuffer>) writing(resource);
        return reinterpret_cast<H>(resource.native);
    }
    template<typename H> H translate(H id) {
        return id ? native<H>(reinterpret_cast<uintptr_t>(id)) : VK_NULL_HANDLE;
    }
    template<typename H> H *handles(Arguments &args, const H *ids, uint32_t count) {
        VALID(count <= 65536);
        H *values = args.copy(ids, count);
        for (uint32_t i = 0; i < count; ++i) values[i] = translate(values[i]);
        return values;
    }
    template<typename H> uint64_t add(H h, uint64_t parent = 0) {
        VALID(h);
        objects.emplace(++last, Resource{kind<H>(), reinterpret_cast<uintptr_t>(h), parent});
        stats.outstanding = uint32_t(objects.size());
        return last;
    }
    template<typename H, typename Info, typename F>
    VkResult create(Arguments &args, uint64_t output, Info *info, F createFn) {
        H handle = VK_NULL_HANDLE;
        auto status = createFn(gpu.device, info, nullptr, &handle);
        if (status == VK_SUCCESS) {
            const auto id = add(handle);
            if constexpr (std::is_same_v<H, VkBuffer>) objects.at(id).bytes = info->size;
            if constexpr (std::is_same_v<H, VkImage>) objects.at(id).format = info->format;
            if constexpr (std::is_same_v<H, VkRenderPass>) objects.at(id).subpasses = info->subpassCount;
            if constexpr (std::is_same_v<H, VkShaderModule>)
                objects.at(id).physical = !readyLinuxLogicalPointersOnly(info->pCode, info->codeSize / 4);
            args.put(output, id);
        }
        return status;
    }
    void drop(uint64_t id, VkObjectType expected);
    void cleanup();
    VkResult idleForCleanup() {
        std::unique_lock<std::mutex> guard;
        if (gpu.hudSubmit) guard = std::unique_lock<std::mutex>(*gpu.hudSubmit);
        return DEVICE(vkDeviceWaitIdle)(gpu.device);
    }
    VkResult control(Arguments &args, uint32_t op);
    VkResult properties(Arguments &args, uint32_t op);
    void modifiers(Arguments &args, VkFormat format, uint64_t record);
    VkResult modern(Arguments &args, uint32_t op);
    VkResult descriptors(Arguments &args, uint32_t op);
    VkResult recording(Arguments &args, uint32_t op);
    VkResult heaps(Arguments &args, uint32_t op);
    std::map<VkDescriptorType, size_t> descriptorSizes;
    size_t heapDescriptorBytes(VkDescriptorType type);
    VkImageViewCreateInfo *viewInfo(Arguments &args, uint64_t address);
    VkSamplerCreateInfo *samplerInfos(Arguments &args, uint64_t address, uint32_t count);
    const VkShaderDescriptorSetAndBindingMappingInfoEXT *mappings(Arguments &args, uint64_t address);
    VkPipelineLayout pipelineLayout(VkPipelineLayout id, VkPipelineCreateFlags2 flags);
    void convertDescriptor(VkDescriptorType type, uint8_t *data);
    VkWriteDescriptorSet *writes(Arguments &args, uint64_t addr, uint32_t count, bool push);
    bool convertStage(Arguments &args, VkPipelineShaderStageCreateInfo &stage);
    void retireChildren(uint64_t parent);
    void features(Arguments &args, uint64_t record, bool validate);
    VkResult resources(Arguments &args, uint32_t op);
    VkResult commands(Arguments &args, uint32_t op);
    VkResult pipelines(Arguments &args, uint32_t op);
    VkResult wsi(Arguments &args, uint32_t op);
    void releaseChain(uint64_t id);
    void releaseRetainedImage(bool detach);
    VkResult submit(Arguments &args);
    void sync(const ReadyLinuxMemory &access, bool upload, VkQueue queue = VK_NULL_HANDLE,
              uint32_t count = 0, const VkSubmitInfo *legacy = nullptr, const VkSubmitInfo2 *modern = nullptr);
    void draw(VkCommandBuffer cmd, const uint64_t *a, uint32_t op) {
        if (op == RVK_CmdDraw)
            DEVICE(vkCmdDraw)(cmd, a[1], a[2], a[3], a[4]);
        else
            DEVICE(vkCmdDrawIndexed)(cmd, a[1], a[2], a[3], int32_t(a[4]), a[5]);
        ++stats.draws;
    }
    std::function<Import(uint64_t)> find;
    bool tiled = false;
    // Where the image starts in imported memory, after checking that the
    // driver lays its planes out as the guest was told.
    uint64_t place(uint64_t image, const Resource &block, uint64_t offset) {
        const auto &resource = object<VkImage>(image);
        if (!resource.planes.told) return offset;
        VALID(block.lease);
        const auto native = reinterpret_cast<VkImage>(resource.native);
        VkMemoryRequirements needs{};
        DEVICE(vkGetImageMemoryRequirements)(gpu.device, native, &needs);
        uint64_t start = 0;
        for (unsigned i = 0; i < resource.planes.told; ++i) {
            const VkImageSubresource plane{VkImageAspectFlags(resource.planes.modifier ? VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT :
                resource.planes.told == 1 ? VK_IMAGE_ASPECT_COLOR_BIT :
                i ? VK_IMAGE_ASPECT_PLANE_1_BIT : VK_IMAGE_ASPECT_PLANE_0_BIT), 0, 0};
            VkSubresourceLayout actual{};
            DEVICE(vkGetImageSubresourceLayout)(gpu.device, native, &plane, &actual);
            const auto &wanted = resource.planes.layout[i];
            REQUIRE(actual.rowPitch == wanted.rowPitch && wanted.offset >= actual.offset &&
                    (!i || wanted.offset - actual.offset == start), VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT);
            start = wanted.offset - actual.offset;
        }
        VALID(offset <= block.bytes && start <= block.bytes - offset && needs.size <= block.bytes - offset - start);
        REQUIRE(!((offset + start) % needs.alignment), VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT);
        return offset + start;
    }
    VkQueue nativeQueue(uint64_t id) const {
        VALID(id && (id == queueID || id == copyID));
        return id == queueID ? gpu.queue : gpu.copy;
    }
    // A pool reset must also invalidate references from primaries in other pools.
    // Do this lazily, without walking the game's object table on each reset.
    Recording &current(Resource &buffer) {
        VALID(buffer.recording && buffer.recording->poolReset);
        auto &record = *buffer.recording;
        VALID(record.serial > *record.poolReset);
        REQUIRE(record.error == VK_SUCCESS, record.error);
        return record;
    }
    Recording &writing(Resource &buffer) {
        auto &record = current(buffer);
        VALID(!record.executable);
        return record;
    }
    // Cmd* calls are void in the guest. Report a rejected command at EndCommandBuffer
    // without preventing unrelated buffers or a fresh recording from running.
    void rejectRecording(uint32_t op, uint64_t id, VkResult result) {
        if (op >= RVK_Count || std::strncmp(names[op], "Cmd", 3)) return;
        auto it = objects.find(id);
        if (it != objects.end() && it->second.recording && it->second.recording->error == VK_SUCCESS)
            it->second.recording->error = result;
    }
    VkCommandBufferBeginInfo *beginInfo(Arguments &args, const Resource &buffer, Recording &record);
    void execute(Arguments &args, VkCommandBuffer cmd, Resource &buffer);
    // Both submit paths accept only a primary for the target queue, with the
    // same live secondary recordings that the native driver saw at execute.
    VkCommandBuffer commandBuffer(uint64_t id, uint64_t queue, Submission &batch) {
        auto &buffer = object<VkCommandBuffer>(id);
        VALID(!buffer.secondary && buffer.copies == (queue == copyID));
        auto &record = current(buffer);
        batch.include(record);
        for (const auto &[child, serial] : record.secondaries) {
            auto &nested = current(object<VkCommandBuffer>(child));
            VALID(nested.serial == serial && (!nested.primary || nested.primary == record.serial));
            batch.include(nested);
        }
        return reinterpret_cast<VkCommandBuffer>(buffer.native);
    }
    const VkCommandBuffer *commandBuffers(Arguments &args, const VkCommandBuffer *guest, uint32_t count,
                                          uint64_t queue, Submission &batch) {
        VALID(count <= 65536);
        auto *list = args.copy(guest, count);
        for (uint32_t i = 0; i < count; ++i) list[i] = commandBuffer(uintptr_t(list[i]), queue, batch);
        return list;
    }
    uint64_t guestQueue(uint64_t family) const {
        VALID(family ? family == 1 && copyID : queueID);
        return family ? copyID : queueID;
    }
    // What the guest reads about its families. Neither has sparse binds.
    std::vector<VkQueueFamilyProperties> guestFamilies() {
        const auto query = INSTANCE(vkGetPhysicalDeviceQueueFamilyProperties);
        uint32_t count = 0;
        query(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> all(count), own(familyCount(gpu));
        query(physical, &count, all.data());
        for (uint32_t i = 0; i < own.size(); ++i) {
            const auto index = nativeFamily(gpu, i);
            VALID(index < count);
            own[i] = all[index];
            own[i].queueCount = 1;
            own[i].queueFlags &= ~VK_QUEUE_SPARSE_BINDING_BIT;
        }
        return own;
    }
    // Memory that comes from outside belongs to no queue of the guest and is
    // already there. FOREIGN and EXTERNAL describe no transfer here.
    void families(uint32_t &source, uint32_t &target) const {
        const auto outside = [](uint32_t index) { return index == VK_QUEUE_FAMILY_FOREIGN_EXT || index == VK_QUEUE_FAMILY_EXTERNAL; };
        if (find && (outside(source) || outside(target))) source = target = VK_QUEUE_FAMILY_IGNORED;
        for (auto *index : {&source, &target})
            if (*index != VK_QUEUE_FAMILY_IGNORED) *index = nativeFamily(gpu, *index);
    }
    int32_t call(Arguments &args, uint32_t op);
    int32_t decode(const ReadyLinuxMemory &memory, ReadyLinuxMessage &message, std::unique_lock<std::mutex> &guard) {
        Arguments args{memory, message.args, guard, reuse, active};
        return call(args, message.value);
    }
};

ReadyLinuxVulkan::ReadyLinuxVulkan(VkInstance i, PFN_vkGetInstanceProcAddr g, VkPhysicalDevice p,
                                   const ReadyLinuxTransfer &gpu, QueueOwner queue, Present present,
                                   const ReadyLinuxFeatures *features, ReadyLinuxSnapshot snapshot,
                                   std::function<bool()> cancelled, ReadyLinuxGuard guard, Alias share, Scanout direct, bool immediate,
                                   bool planeFormat)
    : state(new State(i, g, p, gpu, std::move(queue), std::move(present), features, snapshot,
                      std::move(cancelled), guard, share, std::move(direct), immediate, planeFormat)) {}

ReadyLinuxVulkan::~ReadyLinuxVulkan()
{
    if (state->totals) {
        for (size_t op = 0; op < RVK_Count; ++op) (*state->totals)[op].report(names[op]);
    }
    if (state->sharedMaps || state->stagedMaps)
        std::fprintf(stderr, "READY_LINUX_MEMORY shared=%u shared_bytes=%llu staged=%u staged_bytes=%llu\n",
            state->sharedMaps, (unsigned long long)state->sharedBytes, state->stagedMaps,
            (unsigned long long)state->stagedBytes);
    if (state->sourceReads)
        std::fprintf(stderr, "READY_LINUX_UPLOAD reads=%llu bytes=%llu\n",
            (unsigned long long)state->sourceReads, (unsigned long long)state->sourceBytes);
    if (state->trace && state->readbackTotal)
        std::fprintf(stderr, "READY_LINUX_VK readback_bytes=%llu compared_bytes=%llu physical_addressing=%d\n",
            (unsigned long long)state->readbackTotal, (unsigned long long)state->readbackCompared,
            int(state->physicalAddressing));
    if (state->stats.poolMisses)
        std::fprintf(stderr, "READY_LINUX_DESCRIPTORS exhausted=%u recovered=%u unresolved=%u\n",
            state->stats.poolMisses, state->stats.poolRecovered, state->stats.poolMisses - state->stats.poolRecovered);
    // On the owner thread, after the last callback, including on guest errors.
    if (!state->objects.empty() || !state->chains.empty() || state->retainedImage) {
        try {
            state->idleForCleanup();
            state->cleanup();
        } catch (...) {
            std::fprintf(stderr, "READY_LINUX_VK cleanup failed\n");
        }
    }
}

VkPresentModeKHR ReadyLinuxVulkan::presentMode() { return presenting; }

void ReadyLinuxVulkan::imports(std::function<Import(uint64_t)> find, bool tiled)
{
    std::lock_guard<std::mutex> guard(state->lock);
    state->find = std::move(find);
    state->tiled = tiled;
}

void ReadyLinuxVulkan::opens(Open open)
{
    std::lock_guard<std::mutex> guard(state->lock);
    state->open = std::move(open);
}

ReadyLinuxVulkan::Stats ReadyLinuxVulkan::statistics() const
{
    std::lock_guard<std::mutex> guard(state->lock);
    auto snapshot = state->stats;
    // Unmatched pool errors remain failures until a successful retry.
    snapshot.failures += snapshot.poolMisses - snapshot.poolRecovered;
    return snapshot;
}

int32_t ReadyLinuxVulkan::dispatch(ReadyLinuxMessage &message, const ReadyLinuxMemory &memory) noexcept
{
    std::unique_lock<std::mutex> guard(state->lock, std::defer_lock);
    const auto op = message.value;
    std::optional<ready_linux::Sample> sample;
    if (state->totals && op < RVK_Count) {
        const auto start = ready_linux::now();
        const bool busy = !guard.try_lock();
        if (busy) readyLinuxEnter(guard);
        sample.emplace(state->active, (*state->totals)[op], start, busy);
    } else readyLinuxEnter(guard);
    try {
        VALID(op < RVK_Count);
        if (state->trace && state->traceCount++ < 4096)
            std::fprintf(stderr, "READY_LINUX_VK call=%s\n", names[op]);
        // Only scalar parameters after the command buffer. No pointer-bearing
        // command can skip Arguments or its checked guest memory accesses.
        if (state->scalarDraw && (op == RVK_CmdDraw || op == RVK_CmdDrawIndexed)) {
            state->draw(state->native<VkCommandBuffer>(message.args[0]), message.args, op);
            return VK_SUCCESS;
        }
        const auto result = state->decode(memory, message, guard);
        if (op == RVK_AllocateDescriptorSets && State::poolMiss(result)) {
            if (++state->stats.poolMisses == 1)
                std::fprintf(stderr, "READY_LINUX_DESCRIPTORS pool-status=%d waiting-for-retry\n", result);
        } else if (result < 0 && result != VK_ERROR_FORMAT_NOT_SUPPORTED && state->stats.failures++ < 10)
            std::fprintf(stderr, "READY_LINUX_VK command=%s status=%d\n", names[op], result);
        return result;
    } catch (const Invalid &error) {
        if (state->stats.failures++ < 10)
            std::fprintf(stderr, "READY_LINUX_VK rejected=%s status=%d line=%d\n",
                         op < RVK_Count ? names[op] : "unknown", int(error.result), error.line);
        state->rejectRecording(op, message.args[0], error.result);
        return error.result;
    } catch (...) {
        ++state->stats.failures;
        state->rejectRecording(op, message.args[0], VK_ERROR_OUT_OF_HOST_MEMORY);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
}

int32_t ReadyLinuxVulkan::State::call(Arguments &args, uint32_t op)
{
    const auto *a = args.a;
    // The guest profile disables sparse resources, and no queue that it
    // advertises has them. Empty sparse requirements are therefore exact.
    if (op == RVK_GetPhysicalDeviceSparseImageFormatProperties ||
        op == RVK_GetPhysicalDeviceSparseImageFormatProperties2) {
        owner(a[0]);
        args.put(a[op == RVK_GetPhysicalDeviceSparseImageFormatProperties ? 6 : 2], uint32_t(0));
        return VK_SUCCESS;
    }
    if (op >= RVK_GetPhysicalDeviceFeatures2 && op <= RVK_GetDeviceQueue2) return properties(args, op);
    if ((op >= RVK_CreateHeadlessSurfaceEXT && op <= RVK_QueuePresentKHR) ||
        op == RVK_GetPhysicalDeviceSurfaceCapabilities2KHR || op == RVK_GetPhysicalDeviceSurfaceFormats2KHR)
        return wsi(args, op);
    if ((op >= RVK_EnumerateInstanceVersion && op <= RVK_DeviceWaitIdle) ||
        (op >= RVK_GetPhysicalDeviceExternalSemaphoreProperties && op <= RVK_GetPhysicalDeviceExternalFenceProperties))
        return control(args, op);
    if (op >= RVK_GetPhysicalDeviceDescriptorSizeEXT && op <= RVK_CmdPushDataEXT) return heaps(args, op);
    VALID(deviceID);
    if (op >= RVK_GetRenderAreaGranularity && op <= RVK_CreateRenderPass2) {
        VALID(a[0] == deviceID);
        switch (op) {
        case RVK_GetRenderAreaGranularity: {
            VkExtent2D extent{};
            DEVICE(vkGetRenderAreaGranularity)(gpu.device, native<VkRenderPass>(a[1]), &extent);
            args.put(a[2], extent);
            return VK_SUCCESS;
        }
        case RVK_TrimCommandPool:
            VALID(!a[2]);
            DEVICE(vkTrimCommandPool)(gpu.device, native<VkCommandPool>(a[1]), 0);
            return VK_SUCCESS;
        case RVK_CreateSamplerYcbcrConversion:
            SUPPORTED(!a[2] && profile && profile->v11.samplerYcbcrConversion);
            return create<VkSamplerYcbcrConversion>(args, a[3],
                args.infos<VkSamplerYcbcrConversionCreateInfo>(a[1], VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO),
                DEVICE(vkCreateSamplerYcbcrConversion));
        case RVK_DestroySamplerYcbcrConversion:
            drop(a[1], VK_OBJECT_TYPE_SAMPLER_YCBCR_CONVERSION);
            return VK_SUCCESS;
        case RVK_CreateRenderPass2:
            return pipelines(args, op);
        }
    }
    if (op == RVK_GetDeviceImageSparseMemoryRequirements || op == RVK_GetImageSparseMemoryRequirements ||
        op == RVK_GetImageSparseMemoryRequirements2) {
        VALID(a[0] == deviceID);
        args.put(a[2], uint32_t(0));
        return VK_SUCCESS;
    }
    if (op == RVK_QueueBindSparse) {
        const auto target = nativeQueue(a[0]);
        SUPPORTED(!a[1]);
        auto fence = a[3] ? native<VkFence>(a[3]) : VK_NULL_HANDLE;
        auto submit = DEVICE(vkQueueSubmit);
        return queue([&] { return submit(target, 0, nullptr, fence); });
    }
    if (op == RVK_GetDeviceMemoryCommitment) {
        VALID(a[0] == deviceID);
        VkDeviceSize value{};
        DEVICE(vkGetDeviceMemoryCommitment)(gpu.device, native<VkDeviceMemory>(a[1]), &value);
        args.put(a[2], value);
        return VK_SUCCESS;
    }
    if (op == RVK_GetImageSubresourceLayout) {
        VALID(a[0] == deviceID);
        VkSubresourceLayout value{};
        DEVICE(vkGetImageSubresourceLayout)(gpu.device, native<VkImage>(a[1]), args.copy<VkImageSubresource>(a[2]), &value);
        args.put(a[3], value);
        return VK_SUCCESS;
    }
    if (op == RVK_GetImageDrmFormatModifierPropertiesEXT) {
        VALID(a[0] == deviceID);
        const auto &planes = object<VkImage>(a[1]).planes;
        VALID(planes.told);
        auto *out = args.copy<VkImageDrmFormatModifierPropertiesEXT>(a[2]);
        out->drmFormatModifier = planes.modifier;
        args.put(a[2], *out);
        return VK_SUCCESS;
    }
    if (op == RVK_CmdNextSubpass) {
        auto &buffer = object<VkCommandBuffer>(a[0]);
        auto &record = writing(buffer);
        VALID(!buffer.secondary && record.scope == Recording::RenderPass);
        ++record.subpass;
        record.acceptsSecondaries = a[1] == VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS;
        DEVICE(vkCmdNextSubpass)(reinterpret_cast<VkCommandBuffer>(buffer.native), VkSubpassContents(a[1]));
        return VK_SUCCESS;
    }
    if (op == RVK_CmdPushDescriptorSet) {
        VALID(a[4] <= 65536 && profile && profile->supports(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME));
        DEVICE(vkCmdPushDescriptorSetKHR)(native<VkCommandBuffer>(a[0]), VkPipelineBindPoint(a[1]),
            native<VkPipelineLayout>(a[2]), a[3], a[4], writes(args, a[5], a[4], true));
        return VK_SUCCESS;
    }
    if ((op >= RVK_GetBufferMemoryRequirements2 && op <= RVK_GetQueryPoolResults) ||
        op == RVK_GetDeviceImageSubresourceLayout || op == RVK_GetImageSubresourceLayout2)
        return modern(args, op);
    if (op >= RVK_CreateDescriptorSetLayout && op <= RVK_UpdateDescriptorSetWithTemplate) return descriptors(args, op);
    if (op == RVK_CreateComputePipelines) {
        VALID(a[0] == deviceID);
        return pipelines(args, op);
    }
    if (op >= RVK_CmdBeginRendering && op <= RVK_CmdExecuteCommands) return recording(args, op);
    if (op == RVK_QueueWaitIdle || op == RVK_QueueSubmit) {
        if (op == RVK_QueueSubmit) return submit(args);
        // The other queue may still have to bring what this one waits for, so nobody can hold
        // the owner's thread or the lock until then: wait for a fence behind all that is there.
        const auto target = nativeQueue(a[0]);
        const auto put = DEVICE(vkQueueSubmit);
        const auto wait = DEVICE(vkWaitForFences);
        const VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fence{};
        if (const auto result = DEVICE(vkCreateFence)(gpu.device, &info, nullptr, &fence)) return result;
        const auto id = add(fence); // so that it goes with the device if nobody waits to the end
        auto status = VkResult(queue([&] { return put(target, 0, nullptr, fence); }));
        const bool unused = status != VK_SUCCESS;
        if (!unused) status = waitDriver(args, UINT64_MAX, [&](uint64_t ns) { return wait(gpu.device, 1, &fence, VK_TRUE, ns); });
        if ((unused || status == VK_SUCCESS) && objects.count(id)) drop(id, VK_OBJECT_TYPE_FENCE);
        if (status == VK_SUCCESS) sync(args.access, false);
        return status;
    }
    if (op == RVK_AllocationSize || (op >= RVK_CreateBuffer && op <= RVK_DestroySemaphore)) {
        VALID(a[0] == deviceID);
        return resources(args, op);
    }
    if (op >= RVK_CreateCommandPool && op <= RVK_FreeCommandBuffers) VALID(a[0] == deviceID);
    if (op >= RVK_CreateShaderModule && op <= RVK_DestroyPipeline) {
        VALID(a[0] == deviceID);
        return pipelines(args, op);
    }
    return commands(args, op);
}

VkResult ReadyLinuxVulkan::State::control(Arguments &args, uint32_t op)
{
    const auto *a = args.a;
    // Wine requests external semaphore capabilities even for a headless
    // Win64 instance. The owner uses Vulkan 1.3, where these queries are core.
    constexpr VkExtensionProperties capabilities[] = {
        {VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_SPEC_VERSION},
        {VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_SPEC_VERSION},
        {VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME, VK_KHR_EXTERNAL_FENCE_CAPABILITIES_SPEC_VERSION},
        {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_SPEC_VERSION},
        {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_SURFACE_SPEC_VERSION},
        {VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_SPEC_VERSION},
        {VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME, VK_KHR_GET_SURFACE_CAPABILITIES_2_SPEC_VERSION},
    };
    const uint32_t enabled = present ? uint32_t(std::size(capabilities)) : 4u;
    switch (op) {
    case RVK_EnumerateInstanceVersion:
        // This restricted interface implements the 1.0 graphics path.
        args.put(a[0], uint32_t(profile || open ? VK_API_VERSION_1_3 : VK_API_VERSION_1_0));
        break;
    case RVK_EnumerateInstanceLayerProperties:
        args.put(a[0], uint32_t(0));
        break;
    case RVK_EnumerateInstanceExtensionProperties:
        if (a[0]) return VK_ERROR_LAYER_NOT_PRESENT;
        return enumerate(args, a[1], a[2], capabilities, enabled);
    case RVK_CreateInstance: {
        auto *info = args.infos<VkInstanceCreateInfo>(a[0], VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
        if (info->enabledLayerCount) return VK_ERROR_LAYER_NOT_PRESENT;
        VALID(info->enabledExtensionCount <= 128);
        const auto extensions = args.copy(info->ppEnabledExtensionNames, info->enabledExtensionCount);
        for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
            const auto *name = args.string(extensions[i]);
            if (std::none_of(capabilities, capabilities + enabled,
                    [&](const auto &entry) { return !std::strcmp(entry.extensionName, name); }))
                return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        Application application;
        if (info->pApplicationInfo) {
            auto *app = args.optional(info->pApplicationInfo, VK_STRUCTURE_TYPE_APPLICATION_INFO);
            if (VK_API_VERSION_MAJOR(app->apiVersion) > 1) return VK_ERROR_INCOMPATIBLE_DRIVER;
            if (open) {
                application.name = args.label(app->pApplicationName);
                application.engine = args.label(app->pEngineName);
                application.version = app->applicationVersion;
                application.engineVersion = app->engineVersion;
                application.api = app->apiVersion;
            }
        }
        SUPPORTED(!a[1]);
        const auto instanceID = ++last, card = ++last;
        instances.emplace(instanceID, Instance{card, std::move(application)});
        args.put(a[2], instanceID);
        break;
    }
    case RVK_DestroyInstance:
        VALID(instances.count(a[0]) && (instances.size() > 1 || !deviceID));
        instances.erase(a[0]);
        if (instances.empty()) surfaces.clear();
        break;
    case RVK_EnumeratePhysicalDevices:
        VALID(instances.count(a[0]));
        if (a[2]) {
            if (!*args.copy<uint32_t>(a[1])) return VK_INCOMPLETE;
            args.put(a[2], instances.at(a[0]).card);
        }
        args.put(a[1], uint32_t(1));
        break;
    case RVK_DestroyDevice:
    case RVK_DeviceWaitIdle: {
        if (op == RVK_DestroyDevice) settle(args);
        VALID(deviceID && a[0] == deviceID);
        auto result = queue([&] { return idleForCleanup(); });
        if (op == RVK_DestroyDevice) {
            cleanup();
            deviceID = queueID = copyID = 0;
        } else if (result == VK_SUCCESS) sync(args.access, false);
        return VkResult(result);
    }
    case RVK_GetDeviceQueue:
        VALID(deviceID && a[0] == deviceID && !a[2]);
        args.put(a[3], guestQueue(a[1]));
        break;
    default:
        const auto &guest = ask(a[0]);
        switch (op) {
        case RVK_GetPhysicalDeviceExternalSemaphoreProperties: {
            auto *info = args.infos<VkPhysicalDeviceExternalSemaphoreInfo>(a[1], VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO);
            VkExternalSemaphoreProperties properties{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
            INSTANCE(vkGetPhysicalDeviceExternalSemaphoreProperties)(physical, info, &properties);
            args.put(a[2], properties);
            break;
        }
        case RVK_GetPhysicalDeviceExternalBufferProperties: {
            auto *info = args.infos<VkPhysicalDeviceExternalBufferInfo>(a[1], VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO);
            VkExternalBufferProperties properties{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
            INSTANCE(vkGetPhysicalDeviceExternalBufferProperties)(physical, info, &properties);
            args.put(a[2], properties);
            break;
        }
        case RVK_GetPhysicalDeviceExternalFenceProperties: {
            auto *info = args.infos<VkPhysicalDeviceExternalFenceInfo>(a[1], VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO);
            VkExternalFenceProperties properties{VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES};
            INSTANCE(vkGetPhysicalDeviceExternalFenceProperties)(physical, info, &properties);
            args.put(a[2], properties);
            break;
        }
        case RVK_GetPhysicalDeviceProperties: {
            VkPhysicalDeviceProperties properties{};
            INSTANCE(vkGetPhysicalDeviceProperties)(physical, &properties);
            if (profile) properties.apiVersion = std::min(properties.apiVersion, uint32_t(VK_API_VERSION_1_3));
            args.put(a[1], properties);
            break;
        }
        case RVK_GetPhysicalDeviceMemoryProperties:
            args.put(a[1], gpu.memory);
            break;
        case RVK_GetPhysicalDeviceFeatures:
            // Qt created this shared device without optional features.
            args.put(a[1], profile ? profile->features.features : VkPhysicalDeviceFeatures{});
            break;
        case RVK_GetPhysicalDeviceQueueFamilyProperties: {
            const auto own = guestFamilies();
            enumerate(args, a[1], a[2], own.data(), uint32_t(own.size()));
            break;
        }
        case RVK_GetPhysicalDeviceFormatProperties: {
            VkFormatProperties properties{};
            INSTANCE(vkGetPhysicalDeviceFormatProperties)(physical, VkFormat(a[1]), &properties);
            args.put(a[2], properties);
            break;
        }
        case RVK_GetPhysicalDeviceImageFormatProperties: {
            VkImageFormatProperties properties{};
            auto status = INSTANCE(vkGetPhysicalDeviceImageFormatProperties)(physical, VkFormat(a[1]),
                VkImageType(a[2]), VkImageTiling(a[3]), VkImageUsageFlags(a[4]), VkImageCreateFlags(a[5]), &properties);
            if (!status) args.put(a[6], properties);
            return status;
        }
        case RVK_EnumerateDeviceLayerProperties:
            args.put(a[1], uint32_t(0));
            break;
        case RVK_EnumerateDeviceExtensionProperties: {
            if (a[1]) return VK_ERROR_LAYER_NOT_PRESENT;
            constexpr VkExtensionProperties swapchain{VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_SWAPCHAIN_SPEC_VERSION};
            std::vector<VkExtensionProperties> exposed;
            if (profile) exposed = profile->extensions;
            if (present) exposed.push_back(swapchain);
            if (find) exposed.insert(exposed.end(), std::begin(importing), std::end(importing));
            return enumerate(args, a[2], a[3], exposed.data(), uint32_t(exposed.size()));
        }
        case RVK_CreateDevice: {
            auto *info = args.copy<VkDeviceCreateInfo>(a[1]);
            VALID(info->sType == VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
            if (info->pNext) features(args, uintptr_t(info->pNext), true);
            if (info->enabledExtensionCount) {
                VALID(info->enabledExtensionCount <= 256);
                auto **extensions = args.copy(info->ppEnabledExtensionNames, info->enabledExtensionCount);
                for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
                    auto *name = args.string(extensions[i]);
                    if (present && !std::strcmp(name, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) continue;
                    if (find && std::any_of(std::begin(importing), std::end(importing),
                                            [&](const auto &entry) { return !std::strcmp(entry.extensionName, name); })) continue;
                    if (!profile || !profile->supports(name)) return VK_ERROR_EXTENSION_NOT_PRESENT;
                }
            }
            if (info->enabledLayerCount) return VK_ERROR_LAYER_NOT_PRESENT;
            SUPPORTED(!deviceID && !a[2] && !info->flags && info->queueCreateInfoCount && info->queueCreateInfoCount <= familyCount(gpu));
            const auto *queues = args.infos<VkDeviceQueueCreateInfo>(uintptr_t(info->pQueueCreateInfos),
                VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, info->queueCreateInfoCount);
            bool wanted[2]{};
            for (uint32_t i = 0; i < info->queueCreateInfoCount; ++i) {
                SUPPORTED(!queues[i].flags && queues[i].queueFamilyIndex < familyCount(gpu) && queues[i].queueCount == 1);
                VALID(!std::exchange(wanted[queues[i].queueFamilyIndex], true));
            }
            if (info->pEnabledFeatures) {
                const VkPhysicalDeviceFeatures none{};
                auto *enabled = reinterpret_cast<const unsigned char *>(profile ? &profile->features.features : &none);
                auto *requested = reinterpret_cast<const unsigned char *>(args.copy(info->pEnabledFeatures));
                for (size_t i = 0; i < sizeof(none); ++i) SUPPORTED(!(requested[i] & ~enabled[i]));
            }
            if (open) connect(guest.application, true);
            // What the guest was told about the card holds for the device that it got.
            REQUIRE(!wanted[1] || gpu.copy, VK_ERROR_INITIALIZATION_FAILED);
            deviceID = ++last;
            queueID = wanted[0] ? ++last : 0;
            copyID = wanted[1] ? ++last : 0;
            args.put(a[3], deviceID);
            break;
        }
        default: return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
    }
    return VK_SUCCESS;
}

void ReadyLinuxVulkan::State::retireChildren(uint64_t parent)
{
    for (auto k = objects.begin(); k != objects.end();) {
        if (k->second.parent == parent) k = objects.erase(k);
        else ++k;
    }
    stats.outstanding = uint32_t(objects.size());
}

void ReadyLinuxVulkan::State::drop(uint64_t id, VkObjectType expected)
{
    if (!id) return;
    auto it = objects.find(id);
    VALID(it != objects.end() && it->second.kind == expected);
    auto h = it->second.native;
#define DROP(H, tag) case VK_OBJECT_TYPE_##tag: DEVICE(vkDestroy##H)(gpu.device, reinterpret_cast<Vk##H>(h), nullptr); break
    switch (expected) {
    DROP(Buffer, BUFFER);
    DROP(BufferView, BUFFER_VIEW);
    DROP(Event, EVENT);
    DROP(Sampler, SAMPLER);
    DROP(SamplerYcbcrConversion, SAMPLER_YCBCR_CONVERSION);
    DROP(PipelineCache, PIPELINE_CACHE);
    DROP(QueryPool, QUERY_POOL);
    DROP(DescriptorSetLayout, DESCRIPTOR_SET_LAYOUT);
    case VK_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE:
        DEVICE(vkDestroyDescriptorUpdateTemplate)(gpu.device, reinterpret_cast<VkDescriptorUpdateTemplate>(h), nullptr);
        templates.erase(id);
        break;
    case VK_OBJECT_TYPE_DESCRIPTOR_POOL:
        DEVICE(vkDestroyDescriptorPool)(gpu.device, reinterpret_cast<VkDescriptorPool>(h), nullptr);
        retireChildren(id);
        break;
    DROP(Image, IMAGE);
    DROP(ImageView, IMAGE_VIEW);
    DROP(Fence, FENCE);
    DROP(Semaphore, SEMAPHORE);
    DROP(ShaderModule, SHADER_MODULE);
    DROP(RenderPass, RENDER_PASS);
    DROP(PipelineLayout, PIPELINE_LAYOUT);
    DROP(Pipeline, PIPELINE);
    DROP(Framebuffer, FRAMEBUFFER);
    case VK_OBJECT_TYPE_DEVICE_MEMORY:
        if (it->second.mapped) {
            detach(it->second);
            if (trace) std::fprintf(stderr, "READY_LINUX_VK unmapped bytes=%llu skipped_upload_bytes=%llu implicit=1\n",
                (unsigned long long)it->second.length, (unsigned long long)it->second.mirror.skippedBytes());
            it->second.mirror.reset();
            staged.erase(id);
            sourceMaps.erase(reinterpret_cast<VkDeviceMemory>(h));
            DEVICE(vkUnmapMemory)(gpu.device, reinterpret_cast<VkDeviceMemory>(h));
        }
        if (!it->second.lease) DEVICE(vkFreeMemory)(gpu.device, reinterpret_cast<VkDeviceMemory>(h), nullptr);
        break;
    case VK_OBJECT_TYPE_COMMAND_POOL:
        DEVICE(vkDestroyCommandPool)(gpu.device, reinterpret_cast<VkCommandPool>(h), nullptr);
        retireChildren(id);
        break;
    default: VALID(false);
    }
#undef DROP
    objects.erase(it);
    stats.outstanding = uint32_t(objects.size());
}

void ReadyLinuxVulkan::State::cleanup()
{
    // A cancelled title can leave live views referencing its scanout images.
    // Destroy the views before returning their parent images to the presenter.
    for (auto type : {VK_OBJECT_TYPE_COMMAND_POOL, VK_OBJECT_TYPE_FRAMEBUFFER, VK_OBJECT_TYPE_IMAGE_VIEW}) {
        for (auto it = objects.begin(); it != objects.end();) {
            if (it->second.kind != type) { ++it; continue; }
            uint64_t id = it->first;
            drop(id, type);
            it = objects.upper_bound(id);
        }
    }
    while (!chains.empty()) releaseChain(chains.begin()->first);
    releaseRetainedImage(true);
    for (auto type : {VK_OBJECT_TYPE_FENCE, VK_OBJECT_TYPE_SEMAPHORE,
                     VK_OBJECT_TYPE_DESCRIPTOR_POOL, VK_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE,
                     VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, VK_OBJECT_TYPE_EVENT, VK_OBJECT_TYPE_SAMPLER, VK_OBJECT_TYPE_QUERY_POOL,
                     VK_OBJECT_TYPE_SAMPLER_YCBCR_CONVERSION, VK_OBJECT_TYPE_PIPELINE_CACHE, VK_OBJECT_TYPE_BUFFER_VIEW,
                     VK_OBJECT_TYPE_PIPELINE, VK_OBJECT_TYPE_PIPELINE_LAYOUT,
                     VK_OBJECT_TYPE_RENDER_PASS, VK_OBJECT_TYPE_SHADER_MODULE,
                     VK_OBJECT_TYPE_IMAGE, VK_OBJECT_TYPE_BUFFER, VK_OBJECT_TYPE_DEVICE_MEMORY}) {
        for (auto it = objects.begin(); it != objects.end();) {
            if (it->second.kind != type) { ++it; continue; }
            uint64_t id = it->first;
            drop(id, type);
            it = objects.upper_bound(id);
        }
    }
}

void ReadyLinuxVulkan::State::sync(const ReadyLinuxMemory &memory, bool upload, VkQueue target,
                                   uint32_t count, const VkSubmitInfo *legacy, const VkSubmitInfo2 *modern)
{
    if (upload && !sourceMaps.empty()) {
        // Receive ranges on this thread while the decoded IDs, checked guest
        // addresses and mappings are still protected by the dispatch gate.
        struct Context { State *state; const ReadyLinuxMemory *memory; } context{this, &memory};
        const auto copy = [](void *user, VkDeviceMemory handle, VkDeviceSize first, VkDeviceSize end) -> VkResult {
            auto &ctx = *static_cast<Context *>(user);
            auto it = ctx.state->sourceMaps.find(handle);
            if (it == ctx.state->sourceMaps.end()) return VK_SUCCESS; // shared or unmapped
            auto &block = ctx.state->objects.at(it->second);
            if (!block.mapped || first > end || end > block.bytes) return VK_ERROR_MEMORY_MAP_FAILED;
            first = std::max<VkDeviceSize>(first, block.offset);
            end = std::min<VkDeviceSize>(end, block.offset + block.length);
            if (first >= end) return VK_SUCCESS;
            const auto offset = first - block.offset;
            auto *out = static_cast<uint8_t *>(block.mapped) + offset;
            if (ctx.memory->read(block.guest + offset, out, end - first)) return VK_ERROR_MEMORY_MAP_FAILED;
            ctx.state->sourceBytes += end - first;
            ++ctx.state->sourceReads;
            return VK_SUCCESS;
        };
        const auto result = gpu.uploads->ranges(gpu.device, target, count, legacy, modern, &context, copy);
        REQUIRE(result == VK_SUCCESS, result);
    }
    const auto visit = [&](Resource &block) {
        uint64_t offset = 0, length = block.length;
        if (!upload) {
            readbackTotal += length;
            // Physical shader addresses can cross object boundaries.
            // Fall back to complete comparisons for the whole guest.
            if (!physicalAddressing && !block.writes.intersect(block.offset, block.length, offset, length)) return;
            readbackCompared += length;
        }
        VALID(block.mirror.transfer(memory, block.guest, block.mapped, upload, snapshot, offset, length));
    };
    // A game keeps thousands of objects, and this runs at every submit and wait under the lock.
    for (const uint64_t id : staged) visit(objects.at(id));
}

VkResult ReadyLinuxVulkan::State::resources(Arguments &args, uint32_t op)
{
    auto *a = args.a;
    switch (op) {
    case RVK_CreateBuffer: {
        SUPPORTED(!a[2]);
        auto *info = bufferInfo(args, gpu, a[1]);
        return create<VkBuffer>(args, a[3], info, DEVICE(vkCreateBuffer));
    }
    case RVK_CreateImage: {
        SUPPORTED(!a[2]);
        Planes planes;
        planes.tiled = tiled;
        auto *info = imageInfo(args, gpu, a[1], find ? &planes : nullptr);
        const auto result = create<VkImage>(args, a[3], info, DEVICE(vkCreateImage));
        if (result == VK_SUCCESS) objects.at(last).planes = planes;
        return result;
    }
    case RVK_CreateImageView: {
        SUPPORTED(!a[2]);
        return create<VkImageView>(args, a[3], viewInfo(args, a[1]), DEVICE(vkCreateImageView));
    }
    case RVK_GetBufferMemoryRequirements:
    case RVK_GetImageMemoryRequirements: {
        VkMemoryRequirements needs{};
        if (op == RVK_GetBufferMemoryRequirements)
            DEVICE(vkGetBufferMemoryRequirements)(gpu.device, readBuffer(a[1]), &needs);
        else DEVICE(vkGetImageMemoryRequirements)(gpu.device, native<VkImage>(a[1]), &needs);
        args.put(a[2], needs);
        break;
    }
    case RVK_AllocateMemory: {
        auto *info = args.structure<VkMemoryAllocateInfo>(a[1], VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        info->pNext = args.inputChain(info->pNext, [&](VkStructureType type, uint64_t input) -> void * {
            if (type == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO) {
                auto *flags = args.copy<VkMemoryAllocateFlagsInfo>(input);
                SUPPORTED(!(flags->flags & ~VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT));
                return flags;
            }
            if (type == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) {
                auto *dedicated = args.copy<VkMemoryDedicatedAllocateInfo>(input);
                if (dedicated->buffer) dedicated->buffer = readBuffer(uintptr_t(dedicated->buffer));
                dedicated->image = translate(dedicated->image);
                return dedicated;
            }
            // The guest's library has read the number of the memory from it.
            if (find && a[4] && type == VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR) return &Arguments::ignored;
            return nullptr;
        });
        SUPPORTED(!a[2]);
        if (a[4]) {
            SUPPORTED(find);
            auto import = find(a[4]);
            REQUIRE(import.memory, VK_ERROR_INVALID_EXTERNAL_HANDLE);
            VALID(info->memoryTypeIndex < 32 && import.types >> info->memoryTypeIndex & 1 && info->allocationSize <= import.bytes);
            const uint64_t id = add(import.memory);
            auto &block = objects.at(id);
            block.bytes = import.bytes; // never mapped: no flags
            block.lease = std::move(import.lease);
            args.put(a[3], id);
            return VK_SUCCESS;
        }
        VALID(info->memoryTypeIndex < gpu.memory.memoryTypeCount && info->allocationSize);
        VkDeviceMemory memory{};
        auto result = DEVICE(vkAllocateMemory)(gpu.device, info, nullptr, &memory);
        if (!result) {
            uint64_t id = add(memory);
            auto &block = objects.at(id);
            block.bytes = info->allocationSize;
            block.flags = gpu.memory.memoryTypes[info->memoryTypeIndex].propertyFlags;
            args.put(a[3], id);
            ++stats.allocations;
        }
        return result;
    }
    case RVK_BindBufferMemory:
    case RVK_BindImageMemory: {
        auto &block = object<VkDeviceMemory>(a[2]);
        VkMemoryRequirements req{};
        if (op == RVK_BindBufferMemory)
            DEVICE(vkGetBufferMemoryRequirements)(gpu.device, readBuffer(a[1]), &req);
        else DEVICE(vkGetImageMemoryRequirements)(gpu.device, native<VkImage>(a[1]), &req);
        VALID(a[3] <= block.bytes && req.size <= block.bytes - a[3] && req.alignment && !(a[3] % req.alignment));
        auto memory = native<VkDeviceMemory>(a[2]);
        if (op == RVK_BindBufferMemory) {
            bindBuffer(a[1], a[2], a[3]);
            return DEVICE(vkBindBufferMemory)(gpu.device, readBuffer(a[1]), memory, a[3]);
        }
        block.writes.all();
        return DEVICE(vkBindImageMemory)(gpu.device, native<VkImage>(a[1]), memory, place(a[1], block, a[3]));
    }
    case RVK_AllocationSize:
    case RVK_MapMemory: {
        auto &block = object<VkDeviceMemory>(a[1]);
        if (block.mapped || !(block.flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) || a[2] >= block.bytes || a[4])
            return VK_ERROR_MEMORY_MAP_FAILED;
        if (a[3] == VK_WHOLE_SIZE) a[3] = block.bytes - a[2];
        if (!a[3] || a[3] > block.bytes - a[2]) return VK_ERROR_MEMORY_MAP_FAILED;
        if (op == RVK_AllocationSize) return VK_SUCCESS;
        VALID(a[5] && a[5] <= UINT64_MAX - a[3]);
        const auto memory = native<VkDeviceMemory>(a[1]);
        void *mapping = nullptr;
        VkResult result = DEVICE(vkMapMemory)(gpu.device, memory, a[2], a[3], 0, &mapping);
        if (result) return result;
        // Whole, page-aligned coherent allocations in the Mac's memory only. BAR-backed
        // device memory and partial pages must never be exported this way.
        const bool shared = alias && !a[2] && a[3] == block.bytes &&
            (block.flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) &&
            (gpu.unified || !(block.flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) &&
            alias(a[5], pages(a[3]), mapping, 1);
        if (!shared && args.write(a[5], mapping, a[3])) {
            DEVICE(vkUnmapMemory)(gpu.device, memory);
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
        block.shared = shared;
        if (shared) { ++sharedMaps; sharedBytes += a[3]; }
        else { ++stagedMaps; stagedBytes += a[3]; }
        if (alias && (sharedMaps + stagedMaps <= 8 || (shared && sharedMaps == 1)))
            std::fprintf(stderr, "READY_LINUX_MEMORY map=%s bytes=%llu flags=%#x\n",
                         shared ? "shared" : "staged", (unsigned long long)a[3], block.flags);
        block.mapped = mapping;
        block.guest = a[5];
        block.offset = a[2];
        block.length = a[3];
        if (!block.shared && (block.flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            if (gpu.uploads && gpu.uploads->managed(gpu.device, memory)) {
                // A dedicated transfer source has no device writes. Do not
                // allocate or compare a full readback mirror for it.
                try { sourceMaps.emplace(memory, a[1]); }
                catch (const std::bad_alloc &) {
                    DEVICE(vkUnmapMemory)(gpu.device, memory);
                    block.mapped = nullptr;
                    return VK_ERROR_OUT_OF_HOST_MEMORY;
                }
            } else {
                block.mirror.begin(mapping, block.length, block.guest, mappingGuard);
                staged.insert(a[1]);
            }
        }
        if (trace) std::fprintf(stderr, "READY_LINUX_VK mapped bytes=%llu coherent=%u\n",
            (unsigned long long)block.length, !!(block.flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
        ++stats.reads;
        break;
    }
    case RVK_UnmapMemory: {
        auto &block = object<VkDeviceMemory>(a[1]);
        VALID(block.mapped);
        const auto memory = native<VkDeviceMemory>(a[1]);
        if (block.shared) detach(block);
        else if (sourceMaps.count(memory)) {
            // Preserve even bytes that no command has read yet. After unmap,
            // later commands and remaps must see this last host version.
            VALID(!args.read(block.guest, block.mapped, block.length));
            sourceMaps.erase(memory);
        } else if (block.flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
            VALID(block.mirror.transfer(args.access, block.guest, block.mapped, true, snapshot));
        DEVICE(vkUnmapMemory)(gpu.device, memory);
        if (trace) std::fprintf(stderr, "READY_LINUX_VK unmapped bytes=%llu skipped_upload_bytes=%llu\n",
            (unsigned long long)block.length, (unsigned long long)block.mirror.skippedBytes());
        block.mirror.reset();
        block.mapped = nullptr;
        staged.erase(a[1]);
        a[2] = block.guest;
        a[3] = block.length;
        break;
    }
    case RVK_FlushMappedMemoryRanges:
    case RVK_InvalidateMappedMemoryRanges: {
        const bool flush = op == RVK_FlushMappedMemoryRanges;
        VALID(a[1] && a[1] <= 65536);
        auto *ranges = args.infos<VkMappedMemoryRange>(a[2], VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, a[1]);
        for (size_t i = 0; i < a[1]; ++i) {
            auto &range = ranges[i];
            auto &block = object<VkDeviceMemory>(uintptr_t(range.memory));
            VALID(block.mapped && range.offset >= block.offset && range.offset < block.offset + block.length);
            auto offset = range.offset - block.offset;
            auto size = range.size == VK_WHOLE_SIZE ? block.bytes - range.offset : range.size;
            VALID(size <= block.length - offset);
            range.memory = translate(range.memory);
            // These sources are coherent and only the host can write them.
            // Their bytes are collected before the next consuming operation.
            if (sourceMaps.count(range.memory)) continue;
            auto *mapping = static_cast<uint8_t *>(block.mapped) + offset;
            const bool coherent = block.flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            if (flush && !block.shared) {
                if (coherent) VALID(block.mirror.transfer(args.access, block.guest, block.mapped, true, snapshot, offset, size));
                else VALID(!args.read(block.guest + offset, mapping, size));
            }
            auto result = flush ? DEVICE(vkFlushMappedMemoryRanges)(gpu.device, 1, &range)
                                : DEVICE(vkInvalidateMappedMemoryRanges)(gpu.device, 1, &range);
            if (result) return result;
            if (!flush && !block.shared) {
                if (coherent) VALID(block.mirror.transfer(args.access, block.guest, block.mapped, false, nullptr, offset, size));
                else VALID(!args.write(block.guest + offset, mapping, size));
            }
        }
        break;
    }
    case RVK_CreateFence:
        return create<VkFence>(args, a[3], args.infos<VkFenceCreateInfo>(a[1], VK_STRUCTURE_TYPE_FENCE_CREATE_INFO),
                               DEVICE(vkCreateFence));
    case RVK_CreateSemaphore: {
        auto *info = args.structure<VkSemaphoreCreateInfo>(a[1], VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
        auto *type = args.optional(static_cast<const VkSemaphoreTypeCreateInfo *>(info->pNext),
                                   VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
        VALID(!type || type->semaphoreType == VK_SEMAPHORE_TYPE_BINARY || type->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE);
        info->pNext = type;
        const auto result = create<VkSemaphore>(args, a[3], info, DEVICE(vkCreateSemaphore));
        if (result == VK_SUCCESS) objects.at(last).timeline = type && type->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE;
        return result;
    }
    case RVK_GetFenceStatus: {
        auto result = DEVICE(vkGetFenceStatus)(gpu.device, native<VkFence>(a[1]));
        if (!result) sync(args.access, false);
        return result;
    }
    case RVK_WaitForFences:
    case RVK_ResetFences: {
        VALID(a[1] && a[1] <= 65536);
        auto list = handles(args, reinterpret_cast<const VkFence *>(a[2]), a[1]);
        if (op == RVK_ResetFences) return DEVICE(vkResetFences)(gpu.device, a[1], list);
        const auto wait = DEVICE(vkWaitForFences);
        const auto result = waitDriver(args, a[4], [&](uint64_t ns) {
            return wait(gpu.device, a[1], list, a[3], ns);
        });
        if (!result) sync(args.access, false);
        return result;
    }
    case RVK_DestroyBuffer: drop(a[1], VK_OBJECT_TYPE_BUFFER); break;
    case RVK_DestroyImage:
        if (a[1]) VALID(!object<VkImage>(a[1]).parent);
        drop(a[1], VK_OBJECT_TYPE_IMAGE);
        break;
    case RVK_DestroyImageView: drop(a[1], VK_OBJECT_TYPE_IMAGE_VIEW); break;
    case RVK_FreeMemory: {
        a[3] = a[4] = 0;
        if (!a[1]) break;
        const auto &block = object<VkDeviceMemory>(a[1]);
        VALID(!block.parent);
        if (block.mapped) {
            a[3] = block.guest;
            a[4] = block.length;
        }
        drop(a[1], VK_OBJECT_TYPE_DEVICE_MEMORY);
        break;
    }
    case RVK_DestroyFence: drop(a[1], VK_OBJECT_TYPE_FENCE); break;
    case RVK_DestroySemaphore: drop(a[1], VK_OBJECT_TYPE_SEMAPHORE); break;
    default: return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    return VK_SUCCESS;
}

VkResult ReadyLinuxVulkan::State::submit(Arguments &args)
{
    const auto *a = args.a;
    VALID(a[1] <= 65536);
    const auto target = nativeQueue(a[0]);
    Submission batch;
    // A timeline value array is indexed by the entire corresponding semaphore
    // list, including binary slots. A binary-only side may omit its values.
    auto semaphores = [&](const VkSemaphore *guest, uint32_t count, uint32_t values) {
        auto *list = args.copy(guest, count);
        for (uint32_t j = 0; j < count; ++j) {
            const auto &semaphore = object<VkSemaphore>(uintptr_t(list[j]));
            VALID(!semaphore.timeline || values == count);
            list[j] = reinterpret_cast<VkSemaphore>(semaphore.native);
        }
        return list;
    };
    auto *list = args.copy<VkSubmitInfo>(a[2], a[1]);
    for (size_t i = 0; i < a[1]; ++i) {
        auto &s = list[i];
        VALID(s.sType == VK_STRUCTURE_TYPE_SUBMIT_INFO && s.waitSemaphoreCount <= 65536 && s.signalSemaphoreCount <= 65536);
        VkTimelineSemaphoreSubmitInfo *timeline = nullptr;
        s.pNext = args.inputChain(s.pNext, [&](VkStructureType type, uint64_t address) -> void * {
            if (type != VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) return nullptr;
            VALID(!timeline);
            timeline = args.copy<VkTimelineSemaphoreSubmitInfo>(address);
            VALID(!timeline->waitSemaphoreValueCount || timeline->waitSemaphoreValueCount == s.waitSemaphoreCount);
            VALID(!timeline->signalSemaphoreValueCount || timeline->signalSemaphoreValueCount == s.signalSemaphoreCount);
            timeline->pWaitSemaphoreValues = args.copy(timeline->pWaitSemaphoreValues, timeline->waitSemaphoreValueCount);
            timeline->pSignalSemaphoreValues = args.copy(timeline->pSignalSemaphoreValues, timeline->signalSemaphoreValueCount);
            return timeline;
        });
        s.pWaitSemaphores = semaphores(s.pWaitSemaphores, s.waitSemaphoreCount, timeline ? timeline->waitSemaphoreValueCount : 0);
        s.pWaitDstStageMask = args.copy(s.pWaitDstStageMask, s.waitSemaphoreCount);
        s.pCommandBuffers = commandBuffers(args, s.pCommandBuffers, s.commandBufferCount, a[0], batch);
        s.pSignalSemaphores = semaphores(s.pSignalSemaphores, s.signalSemaphoreCount, timeline ? timeline->signalSemaphoreValueCount : 0);
    }
    VkFence fence = a[3] ? native<VkFence>(a[3]) : VK_NULL_HANDLE;
    sync(args.access, true, target, uint32_t(a[1]), list);
    auto submit = DEVICE(vkQueueSubmit);
    const int32_t result = queue([&] { return submit(target, a[1], list, fence); });
    if (result == VK_SUCCESS) { batch.accepted = true; ++stats.submits; }
    return VkResult(result);
}

VkResult ReadyLinuxVulkan::State::commands(Arguments &args, uint32_t op)
{
    auto *a = args.a;
    switch (op) {
    case RVK_CreateCommandPool: {
        auto *info = args.infos<VkCommandPoolCreateInfo>(a[1], VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
        SUPPORTED(!a[2] && !(info->flags & VK_COMMAND_POOL_CREATE_PROTECTED_BIT));
        const auto family = info->queueFamilyIndex;
        info->queueFamilyIndex = nativeFamily(gpu, info->queueFamilyIndex);
        guestQueue(family);
        const auto result = create<VkCommandPool>(args, a[3], info, DEVICE(vkCreateCommandPool));
        if (result == VK_SUCCESS) {
            auto &pool = objects.at(last);
            pool.copies = family != 0;
            pool.resettable = info->flags & VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        }
        return result;
    }
    case RVK_DestroyCommandPool:
        drop(a[1], VK_OBJECT_TYPE_COMMAND_POOL);
        return VK_SUCCESS;
    case RVK_ResetCommandPool: {
        auto &pool = object<VkCommandPool>(a[1]);
        const auto result = DEVICE(vkResetCommandPool)(gpu.device, reinterpret_cast<VkCommandPool>(pool.native), a[2]);
        if (result == VK_SUCCESS) pool.resetThrough = lastRecording;
        return result;
    }
    case RVK_AllocateCommandBuffers: {
        auto *req = args.infos<VkCommandBufferAllocateInfo>(a[1], VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        uint64_t parent = uintptr_t(req->commandPool);
        req->commandPool = native<VkCommandPool>(parent);
        VALID(req->commandBufferCount && req->commandBufferCount <= 65536);
        VALID(req->level == VK_COMMAND_BUFFER_LEVEL_PRIMARY || req->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY);
        std::vector<VkCommandBuffer> list(req->commandBufferCount);
        VkResult result = DEVICE(vkAllocateCommandBuffers)(gpu.device, req, list.data());
        if (!result) {
            const bool copies = object<VkCommandPool>(parent).copies;
            for (auto &cmd : list) {
                cmd = reinterpret_cast<VkCommandBuffer>(add(cmd, parent));
                auto &buffer = objects.at(last);
                buffer.copies = copies;
                buffer.secondary = req->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
            }
            VALID(!args.write(a[2], list.data(), list.size() * sizeof(list[0])));
        }
        return result;
    }
    case RVK_FreeCommandBuffers: {
        const auto pool = native<VkCommandPool>(a[1]);
        VALID(a[2] && a[2] <= 65536);
        const auto *ids = args.copy<uint64_t>(a[3], a[2]);
        std::vector<VkCommandBuffer> list;
        std::set<uint64_t> released;
        for (size_t i = 0; i < a[2]; ++i) {
            if (!ids[i]) continue;
            const auto &buffer = object<VkCommandBuffer>(ids[i]);
            VALID(buffer.parent == a[1] && released.insert(ids[i]).second);
            list.push_back(reinterpret_cast<VkCommandBuffer>(buffer.native));
        }
        if (!list.empty()) DEVICE(vkFreeCommandBuffers)(gpu.device, pool, uint32_t(list.size()), list.data());
        for (const auto id : released) objects.erase(id);
        stats.outstanding = uint32_t(objects.size());
        return VK_SUCCESS;
    }
    default: break;
    }
    auto &buffer = object<VkCommandBuffer>(a[0]);
    const auto cmd = reinterpret_cast<VkCommandBuffer>(buffer.native);
    switch (op) {
    case RVK_BeginCommandBuffer: {
        const auto &pool = object<VkCommandPool>(buffer.parent);
        VALID(pool.resettable || !buffer.recording || buffer.recording->serial <= pool.resetThrough);
        Recording record;
        auto *info = beginInfo(args, buffer, record);
        if (!buffer.recording) buffer.recording = std::make_unique<Recording>();
        record.error = DEVICE(vkBeginCommandBuffer)(cmd, info);
        record.serial = ++lastRecording;
        record.poolReset = &pool.resetThrough;
        *buffer.recording = std::move(record);
        return buffer.recording->error;
    }
    case RVK_EndCommandBuffer: {
        auto &record = writing(buffer);
        VALID(record.scope == Recording::Outside ||
              (buffer.secondary && (record.usage & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)));
        record.error = DEVICE(vkEndCommandBuffer)(cmd);
        record.executable = record.error == VK_SUCCESS;
        return record.error;
    }
    case RVK_ResetCommandBuffer: {
        VALID(object<VkCommandPool>(buffer.parent).resettable);
        const auto result = DEVICE(vkResetCommandBuffer)(cmd, a[1]);
        if (result == VK_SUCCESS && buffer.recording) *buffer.recording = {};
        return result;
    }
    default: break;
    }
    auto &record = writing(buffer);
    switch (op) {
    case RVK_CmdBeginRenderPass: {
        auto *info = args.infos<VkRenderPassBeginInfo>(a[1], VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
        VALID(!buffer.secondary && !buffer.copies && record.scope == Recording::Outside);
        record.scope = Recording::RenderPass;
        record.framebuffer = uintptr_t(info->framebuffer);
        record.subpass = 0;
        record.acceptsSecondaries = a[2] == VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS;
        info->renderPass = native<VkRenderPass>(uintptr_t(info->renderPass));
        info->framebuffer = native<VkFramebuffer>(uintptr_t(info->framebuffer));
        info->pClearValues = args.copy(info->pClearValues, info->clearValueCount);
        DEVICE(vkCmdBeginRenderPass)(cmd, info, VkSubpassContents(a[2]));
        break;
    }
    case RVK_CmdEndRenderPass:
        VALID(!buffer.secondary && record.scope == Recording::RenderPass);
        record.scope = Recording::Outside;
        DEVICE(vkCmdEndRenderPass)(cmd);
        break;
    case RVK_CmdBindPipeline: {
        auto &pipeline = object<VkPipeline>(a[2]);
        // A precompiled helper that no command has bound cannot have
        // written to memory. Once recorded, assume it can run indefinitely.
        if (pipeline.physical && !physicalAddressing) {
            physicalAddressing = true;
            if (trace) std::fprintf(stderr, "READY_LINUX_VK physical_pipeline bind_point=%u\n", unsigned(a[1]));
        }
        DEVICE(vkCmdBindPipeline)(cmd, VkPipelineBindPoint(a[1]), reinterpret_cast<VkPipeline>(pipeline.native));
        break;
    }
    case RVK_CmdSetViewport:
        DEVICE(vkCmdSetViewport)(cmd, a[1], a[2], args.copy<VkViewport>(a[3], a[2]));
        break;
    case RVK_CmdSetScissor:
        DEVICE(vkCmdSetScissor)(cmd, a[1], a[2], args.copy<VkRect2D>(a[3], a[2]));
        break;
    case RVK_CmdPushConstants:
        DEVICE(vkCmdPushConstants)(cmd, native<VkPipelineLayout>(a[1]), a[2], a[3], a[4], args.copy<uint8_t>(a[5], a[4]));
        break;
    case RVK_CmdDraw:
        draw(cmd, a, op);
        break;
    case RVK_CmdFillBuffer:
        DEVICE(vkCmdFillBuffer)(cmd, writeBuffer(a[1], a[2], a[3]), a[2], a[3], a[4]);
        break;
    case RVK_CmdClearColorImage:
        DEVICE(vkCmdClearColorImage)(cmd, native<VkImage>(a[1]), VkImageLayout(a[2]), args.copy<VkClearColorValue>(a[3]),
                                    a[4], args.copy<VkImageSubresourceRange>(a[5], a[4]));
        break;
    case RVK_CmdCopyBuffer: {
        const auto regions = args.copy<VkBufferCopy>(a[4], a[3]);
        DEVICE(vkCmdCopyBuffer)(cmd, readBuffer(a[1]), copyDestination(a[2], regions, a[3]), a[3], regions);
        break;
    }
    case RVK_CmdCopyImage:
        DEVICE(vkCmdCopyImage)(cmd, native<VkImage>(a[1]), VkImageLayout(a[2]), native<VkImage>(a[3]),
                               VkImageLayout(a[4]), a[5], args.copy<VkImageCopy>(a[6], a[5]));
        break;
    case RVK_CmdBlitImage:
        DEVICE(vkCmdBlitImage)(cmd, native<VkImage>(a[1]), VkImageLayout(a[2]), native<VkImage>(a[3]),
                               VkImageLayout(a[4]), a[5], args.copy<VkImageBlit>(a[6], a[5]), VkFilter(a[7]));
        break;
    case RVK_CmdCopyImageToBuffer: {
        const auto regions = args.copy<VkBufferImageCopy>(a[5], a[4]);
        DEVICE(vkCmdCopyImageToBuffer)(cmd, native<VkImage>(a[1]), VkImageLayout(a[2]),
                                       imageDestination(a[3], a[1], regions, a[4]), a[4], regions);
        break;
    }
    case RVK_CmdCopyBufferToImage:
        DEVICE(vkCmdCopyBufferToImage)(cmd, readBuffer(a[1]), native<VkImage>(a[2]), VkImageLayout(a[3]),
                                       a[4], args.copy<VkBufferImageCopy>(a[5], a[4]));
        break;
    case RVK_CmdSetEvent:
        DEVICE(vkCmdSetEvent)(cmd, native<VkEvent>(a[1]), a[2]);
        break;
    case RVK_CmdResetEvent:
        DEVICE(vkCmdResetEvent)(cmd, native<VkEvent>(a[1]), a[2]);
        break;
    case RVK_CmdWaitEvents:
    case RVK_CmdPipelineBarrier: {
        const auto *barriers = a + (op == RVK_CmdWaitEvents ? 5 : 4);
        VALID(barriers[0] <= 65536 && barriers[2] <= 65536 && barriers[4] <= 65536);
        auto *memory = args.infos<VkMemoryBarrier>(barriers[1], VK_STRUCTURE_TYPE_MEMORY_BARRIER, barriers[0]);
        auto *buffers = args.infos<VkBufferMemoryBarrier>(barriers[3], VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, barriers[2]);
        auto *images = args.infos<VkImageMemoryBarrier>(barriers[5], VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, barriers[4]);
        auto translateFamilies = [&](auto &barrier) { families(barrier.srcQueueFamilyIndex, barrier.dstQueueFamilyIndex); };
        for (uint32_t i = 0; i < barriers[2]; ++i) {
            buffers[i].buffer = readBuffer(uintptr_t(buffers[i].buffer));
            translateFamilies(buffers[i]);
        }
        for (uint32_t i = 0; i < barriers[4]; ++i) {
            images[i].image = translate(images[i].image);
            images[i].oldLayout = backingLayout(images[i].oldLayout);
            images[i].newLayout = backingLayout(images[i].newLayout);
            translateFamilies(images[i]);
        }
        if (op == RVK_CmdWaitEvents) {
            VALID(a[1] && a[1] <= 65536);
            auto *events = handles(args, reinterpret_cast<const VkEvent *>(a[2]), a[1]);
            for (uint32_t i = 0; i < a[1]; ++i) VALID(events[i]);
            DEVICE(vkCmdWaitEvents)(cmd, a[1], events, a[3], a[4], barriers[0], memory,
                                    barriers[2], buffers, barriers[4], images);
        } else {
            DEVICE(vkCmdPipelineBarrier)(cmd, a[1], a[2], a[3], a[4], memory, a[6], buffers, a[8], images);
        }
        break;
    }
    default: return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    return VK_SUCCESS;
}

bool ReadyLinuxVulkan::State::convertStage(Arguments &args, VkPipelineShaderStageCreateInfo &stage)
{
    VALID(stage.sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    bool physical = stage.module && object<VkShaderModule>(uintptr_t(stage.module)).physical;
    stage.module = translate(stage.module);
    stage.pName = args.string(stage.pName);
    bool inlineModule = false;
    stage.pNext = args.inputChain(stage.pNext, [&](VkStructureType type, uint64_t address) -> void * {
        if (type == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO)
            return args.copy<VkPipelineShaderStageRequiredSubgroupSizeCreateInfo>(address);
        if (type == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            auto *module = args.copy<VkShaderModuleCreateInfo>(address);
            VALID(module->codeSize >= 20 && !(module->codeSize % 4));
            module->pCode = args.copy(module->pCode, module->codeSize / 4);
            VALID(module->pCode[0] == 0x07230203);
            if (!readyLinuxLogicalPointersOnly(module->pCode, module->codeSize / 4)) physical = true;
            inlineModule = true;
            return module;
        }
        if (type == VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT)
            return const_cast<VkShaderDescriptorSetAndBindingMappingInfoEXT *>(mappings(args, address));
        return nullptr;
    });
    VALID(stage.module || inlineModule);
    if (auto *guest = stage.pSpecializationInfo) {
        auto *spec = args.copy(guest);
        spec->pMapEntries = args.copy(spec->pMapEntries, spec->mapEntryCount);
        spec->pData = args.copy<uint8_t>(uintptr_t(spec->pData), spec->dataSize);
        stage.pSpecializationInfo = spec;
    }
    return physical;
}

VkResult ReadyLinuxVulkan::State::pipelines(Arguments &args, uint32_t op)
{
    auto *a = args.a;
    switch (op) {
    case RVK_CreateShaderModule: {
        auto *info = args.infos<VkShaderModuleCreateInfo>(a[1], VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        VALID(!a[2] && info->codeSize >= 20 && !(info->codeSize % 4));
        info->pCode = args.copy(info->pCode, info->codeSize / 4);
        VALID(info->pCode[0] == 0x07230203);
        return create<VkShaderModule>(args, a[3], info, DEVICE(vkCreateShaderModule));
    }
    case RVK_CreatePipelineLayout: {
        auto *info = args.infos<VkPipelineLayoutCreateInfo>(a[1], VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        SUPPORTED(!a[2]);
        info->pSetLayouts = handles(args, info->pSetLayouts, info->setLayoutCount);
        info->pPushConstantRanges = args.copy(info->pPushConstantRanges, info->pushConstantRangeCount);
        return create<VkPipelineLayout>(args, a[3], info, DEVICE(vkCreatePipelineLayout));
    }
    case RVK_CreateRenderPass2: {
        auto *info = args.infos<VkRenderPassCreateInfo2>(a[1], VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2);
        SUPPORTED(!a[2]);
        auto *attachments = args.infos<VkAttachmentDescription2>(uintptr_t(info->pAttachments),
            VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, info->attachmentCount);
        for (uint32_t j = 0; j < info->attachmentCount; ++j) {
            attachments[j].initialLayout = backingLayout(attachments[j].initialLayout);
            attachments[j].finalLayout = backingLayout(attachments[j].finalLayout);
        }
        info->pAttachments = attachments;
        info->pDependencies = args.infos<VkSubpassDependency2>(uintptr_t(info->pDependencies),
            VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, info->dependencyCount);
        info->pCorrelatedViewMasks = args.copy(info->pCorrelatedViewMasks, info->correlatedViewMaskCount);
        auto *subpasses = args.infos<VkSubpassDescription2>(uintptr_t(info->pSubpasses),
            VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2, info->subpassCount);
        auto refs = [&](const VkAttachmentReference2 *in, uint32_t count) {
            auto *out = args.infos<VkAttachmentReference2>(uintptr_t(in), VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, count);
            for (uint32_t i = 0; i < count; ++i) out[i].layout = backingLayout(out[i].layout);
            return out;
        };
        for (uint32_t i = 0; i < info->subpassCount; ++i) {
            auto &s = subpasses[i];
            s.pInputAttachments = refs(s.pInputAttachments, s.inputAttachmentCount);
            s.pColorAttachments = refs(s.pColorAttachments, s.colorAttachmentCount);
            if (s.pResolveAttachments) s.pResolveAttachments = refs(s.pResolveAttachments, s.colorAttachmentCount);
            if (s.pDepthStencilAttachment) s.pDepthStencilAttachment = refs(s.pDepthStencilAttachment, 1);
            s.pPreserveAttachments = args.copy(s.pPreserveAttachments, s.preserveAttachmentCount);
        }
        info->pSubpasses = subpasses;
        return create<VkRenderPass>(args, a[3], info, DEVICE(vkCreateRenderPass2));
    }
    case RVK_CreateRenderPass: {
        auto *info = args.infos<VkRenderPassCreateInfo>(a[1], VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
        SUPPORTED(!a[2]);
        auto *attachments = args.copy(info->pAttachments, info->attachmentCount);
        for (uint32_t j = 0; j < info->attachmentCount; ++j) {
            attachments[j].initialLayout = backingLayout(attachments[j].initialLayout);
            attachments[j].finalLayout = backingLayout(attachments[j].finalLayout);
        }
        info->pAttachments = attachments;
        info->pDependencies = args.copy(info->pDependencies, info->dependencyCount);
        auto *subpasses = args.copy(info->pSubpasses, info->subpassCount);
        for (uint32_t i = 0; i < info->subpassCount; ++i) {
            auto &s = subpasses[i];
            s.pInputAttachments = args.copy(s.pInputAttachments, s.inputAttachmentCount);
            s.pColorAttachments = args.copy(s.pColorAttachments, s.colorAttachmentCount);
            if (s.pResolveAttachments) s.pResolveAttachments = args.copy(s.pResolveAttachments, s.colorAttachmentCount);
            if (s.pDepthStencilAttachment) s.pDepthStencilAttachment = args.copy(s.pDepthStencilAttachment);
            s.pPreserveAttachments = args.copy(s.pPreserveAttachments, s.preserveAttachmentCount);
        }
        info->pSubpasses = subpasses;
        return create<VkRenderPass>(args, a[3], info, DEVICE(vkCreateRenderPass));
    }
    case RVK_CreateFramebuffer: {
        auto *info = args.infos<VkFramebufferCreateInfo>(a[1], VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
        SUPPORTED(!a[2] && !info->flags);
        info->renderPass = native<VkRenderPass>(uintptr_t(info->renderPass));
        info->pAttachments = handles(args, info->pAttachments, info->attachmentCount);
        return create<VkFramebuffer>(args, a[3], info, DEVICE(vkCreateFramebuffer));
    }
    case RVK_CreateComputePipelines: {
        SUPPORTED(a[2] && a[2] <= 256 && !a[4]);
        auto *list = args.copy<VkComputePipelineCreateInfo>(a[3], a[2]);
        std::array<bool, 256> physical{};
        std::vector<uint64_t> uses;
        const auto needs = [&](auto handle) { if (handle) uses.push_back(uintptr_t(handle)); };
        needs(a[1]);
        for (size_t i = 0; i < a[2]; ++i) {
            auto &info = list[i];
            VALID(info.sType == VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
            VkPipelineCreateFlags2 flags = 0;
            if (info.pNext) {
                auto *more = args.infos<VkPipelineCreateFlags2CreateInfoKHR>(uintptr_t(info.pNext),
                    VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR);
                flags = more->flags;
                info.pNext = more;
            }
            needs(info.layout);
            needs(info.basePipelineHandle);
            needs(info.stage.module);
            info.layout = pipelineLayout(info.layout, flags);
            info.basePipelineHandle = translate(info.basePipelineHandle);
            physical[i] = convertStage(args, info.stage) || (flags & VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT);
        }
        auto cache = a[1] ? native<VkPipelineCache>(a[1]) : VK_NULL_HANDLE;
        std::vector<VkPipeline> handles(a[2]);
        const auto make = DEVICE(vkCreateComputePipelines);
        const auto result = build(args, uses, [&] { return make(gpu.device, cache, uint32_t(a[2]), list, nullptr, handles.data()); });
        for (size_t i = 0; i < handles.size(); ++i) {
            if (!handles[i]) continue;
            const auto id = add(handles[i]);
            objects.at(id).physical = physical[i];
            handles[i] = reinterpret_cast<VkPipeline>(id);
        }
        VALID(!args.write(a[5], handles.data(), handles.size() * sizeof(handles[0])));
        return result;
    }
    case RVK_CreateGraphicsPipelines: {
        SUPPORTED(a[2] && a[2] <= 256 && !a[4]);
        auto *list = args.copy<VkGraphicsPipelineCreateInfo>(a[3], a[2]);
        std::array<bool, 256> physical{};
        std::vector<uint64_t> uses;
        const auto needs = [&](auto handle) { if (handle) uses.push_back(uintptr_t(handle)); };
        needs(a[1]);
        for (uint32_t i = 0; i < a[2]; ++i) {
            auto &info = list[i];
            VALID(info.sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
            VkPipelineCreateFlags2 flags = info.flags;
            std::optional<VkGraphicsPipelineLibraryFlagsEXT> own; // the parts that this one brings itself
            bool linked = false;
            info.pNext = args.inputChain(info.pNext, [&](VkStructureType type, uint64_t address) -> void * {
                if (type == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
                    auto *render = args.copy<VkPipelineRenderingCreateInfo>(address);
                    render->pColorAttachmentFormats = args.copy(render->pColorAttachmentFormats, render->colorAttachmentCount);
                    return render;
                }
                if (type == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR) {
                    auto *more = args.copy<VkPipelineCreateFlags2CreateInfoKHR>(address);
                    flags = more->flags;
                    return more;
                }
                if (profile && profile->libraries) {
                    if (type == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) {
                        auto *part = args.copy<VkGraphicsPipelineLibraryCreateInfoEXT>(address);
                        own = part->flags;
                        return part;
                    }
                    if (type == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) {
                        auto *parts = args.copy<VkPipelineLibraryCreateInfoKHR>(address);
                        VALID(parts->libraryCount <= 256);
                        auto *list = args.copy(parts->pLibraries, parts->libraryCount);
                        for (uint32_t j = 0; j < parts->libraryCount; ++j) {
                            needs(list[j]);
                            physical[i] |= object<VkPipeline>(uintptr_t(list[j])).physical;
                            list[j] = translate(list[j]);
                        }
                        parts->pLibraries = list;
                        linked = parts->libraryCount;
                        return parts;
                    }
                }
                return nullptr;
            });
            // A library leaves the pointers of the other parts undefined.
            constexpr auto input = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT,
                vertex = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
                fragment = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT,
                output = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
            const VkGraphicsPipelineLibraryFlagsEXT parts = own ? *own :
                linked || (flags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR) ? 0 : input | vertex | fragment | output;
            if (!(parts & (vertex | fragment))) { info.stageCount = 0; info.pStages = nullptr; }
            if (!(parts & input)) { info.pVertexInputState = nullptr; info.pInputAssemblyState = nullptr; }
            if (!(parts & vertex)) { info.pTessellationState = nullptr; info.pViewportState = nullptr; info.pRasterizationState = nullptr; }
            if (!(parts & (fragment | output))) info.pMultisampleState = nullptr;
            if (!(parts & fragment)) info.pDepthStencilState = nullptr;
            if (!(parts & output)) info.pColorBlendState = nullptr;
            if (!linked && !(parts & (vertex | fragment))) info.layout = VK_NULL_HANDLE;
            else {
                needs(info.layout);
                info.layout = pipelineLayout(info.layout, flags);
            }
            needs(info.renderPass);
            needs(info.basePipelineHandle);
            physical[i] |= bool(flags & VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT);
            info.renderPass = translate(info.renderPass);
            info.basePipelineHandle = translate(info.basePipelineHandle);
            VALID(info.stageCount <= 8 && (info.stageCount || !(parts & (vertex | fragment))));
            auto *stages = args.copy(info.pStages, info.stageCount);
            for (uint32_t j = 0; j < info.stageCount; ++j) {
                needs(stages[j].module);
                physical[i] |= convertStage(args, stages[j]);
            }
            info.pStages = stages;
            auto *vertices = info.pVertexInputState ? args.structure<VkPipelineVertexInputStateCreateInfo>(
                uintptr_t(info.pVertexInputState), VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO) : nullptr;
            if (vertices) {
                if (vertices->pNext) {
                    auto *divisors = args.infos<VkPipelineVertexInputDivisorStateCreateInfoEXT>(uintptr_t(vertices->pNext),
                        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT);
                    divisors->pVertexBindingDivisors = args.copy(divisors->pVertexBindingDivisors, divisors->vertexBindingDivisorCount);
                    vertices->pNext = divisors;
                }
                vertices->pVertexBindingDescriptions = args.copy(vertices->pVertexBindingDescriptions, vertices->vertexBindingDescriptionCount);
                vertices->pVertexAttributeDescriptions = args.copy(vertices->pVertexAttributeDescriptions, vertices->vertexAttributeDescriptionCount);
            }
            info.pVertexInputState = vertices;
            info.pInputAssemblyState = args.optional(info.pInputAssemblyState, VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
            info.pTessellationState = args.optional(info.pTessellationState, VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO);
            auto *viewport = args.optional(info.pViewportState, VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
            if (viewport) {
                if (viewport->pViewports) viewport->pViewports = args.copy(viewport->pViewports, viewport->viewportCount);
                if (viewport->pScissors) viewport->pScissors = args.copy(viewport->pScissors, viewport->scissorCount);
            }
            info.pViewportState = viewport;
            if (info.pRasterizationState) {
                auto *rs = args.structure<VkPipelineRasterizationStateCreateInfo>(uintptr_t(info.pRasterizationState),
                    VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
                rs->pNext = args.inputChain(rs->pNext, [&](VkStructureType type, uint64_t address) -> void * {
                    if (type == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT)
                        return args.copy<VkPipelineRasterizationDepthClipStateCreateInfoEXT>(address);
                    if (type == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT)
                        return args.copy<VkPipelineRasterizationStateStreamCreateInfoEXT>(address);
                    return nullptr;
                });
                info.pRasterizationState = rs;
            }
            auto *samples = args.optional(info.pMultisampleState, VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
            if (samples && samples->pSampleMask) {
                VALID(samples->rasterizationSamples && samples->rasterizationSamples <= VK_SAMPLE_COUNT_64_BIT);
                samples->pSampleMask = args.copy(samples->pSampleMask, (samples->rasterizationSamples + 31) / 32);
            }
            info.pMultisampleState = samples;
            info.pDepthStencilState = args.optional(info.pDepthStencilState, VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
            auto *blend = args.optional(info.pColorBlendState, VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
            if (blend) blend->pAttachments = args.copy(blend->pAttachments, blend->attachmentCount);
            info.pColorBlendState = blend;
            auto *dynamic = args.optional(info.pDynamicState, VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
            if (dynamic) dynamic->pDynamicStates = args.copy(dynamic->pDynamicStates, dynamic->dynamicStateCount);
            info.pDynamicState = dynamic;
        }
        std::vector<VkPipeline> handles(a[2]);
        auto cache = a[1] ? native<VkPipelineCache>(a[1]) : VK_NULL_HANDLE;
        const auto make = DEVICE(vkCreateGraphicsPipelines);
        const auto result = build(args, uses, [&] { return make(gpu.device, cache, uint32_t(a[2]), list, nullptr, handles.data()); });
        for (size_t i = 0; i < handles.size(); ++i) {
            if (!handles[i]) continue;
            const auto id = add(handles[i]);
            objects.at(id).physical = physical[i];
            handles[i] = reinterpret_cast<VkPipeline>(id);
        }
        VALID(!args.write(a[5], handles.data(), handles.size() * sizeof(handles[0])));
        return result;
    }
    case RVK_DestroyShaderModule: settle(args, a[1]); drop(a[1], VK_OBJECT_TYPE_SHADER_MODULE); break;
    case RVK_DestroyPipelineLayout: settle(args, a[1]); drop(a[1], VK_OBJECT_TYPE_PIPELINE_LAYOUT); break;
    case RVK_DestroyPipeline: settle(args, a[1]); drop(a[1], VK_OBJECT_TYPE_PIPELINE); break;
    case RVK_DestroyRenderPass: settle(args, a[1]); drop(a[1], VK_OBJECT_TYPE_RENDER_PASS); break;
    case RVK_DestroyFramebuffer: drop(a[1], VK_OBJECT_TYPE_FRAMEBUFFER); break;
    default: return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    return VK_SUCCESS;
}

#include "ReadyLinuxWsi.inc"
#include "ReadyLinuxProperties.inc"
#include "ReadyLinuxModern.inc"
#include "ReadyLinuxDescriptors.inc"
#include "ReadyLinuxHeaps.inc"
#include "ReadyLinuxRecording.inc"

#undef DEVICE
#undef INSTANCE
#undef VALID
#undef REQUIRE
#undef SUPPORTED
