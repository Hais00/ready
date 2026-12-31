// SPDX-License-Identifier: GPL-3.0-only
// Uploads for games which use Vulkan directly. Both Wine backends reach this
// layer below their ABI conversion and above the physical Vulkan device.
#include "ReadyVulkanUploads.h"
#include "ReadyVulkanUploadPolicy.hpp"

#define VULKAN_HPP_NO_TO_STRING
#include <vulkan/vulkan.hpp>
// Unknown or future formats have no entry in these pinned XML tables.
// Let the generated default return zero and use a conservative range.
#undef VULKAN_HPP_ASSERT
#define VULKAN_HPP_ASSERT(x) ((void)0)
#include <vulkan/vulkan_format_traits.hpp>
#undef VULKAN_HPP_ASSERT
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <sys/mman.h>
#include <unordered_map>
#include <utility>
#include <unistd.h>

namespace {
using namespace ready_upload;

// Internal operations always use the physical device dispatch. The caller's
// original entry points (including Ready's queue lock and counters) are kept
// separately for the actual game operations.
#define UPLOAD_DRIVER(X) \
    X(GetDeviceQueue) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements2) \
    X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) X(MapMemory) X(UnmapMemory) \
    X(CreateSemaphore) X(DestroySemaphore) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(ResetCommandBuffer) \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdCopyBuffer) X(CmdPipelineBarrier) X(QueueSubmit)

struct Driver {
    PFN_vkGetDeviceProcAddr resolve{};
    PFN_vkGetSemaphoreCounterValue GetSemaphoreCounterValue{};
    PFN_vkWaitSemaphores WaitSemaphores{};
#define FIELD(name) PFN_vk##name name{};
    UPLOAD_DRIVER(FIELD)
#undef FIELD
    bool load(VkDevice device, PFN_vkGetDeviceProcAddr gdpa)
    {
        resolve = gdpa;
#define LOAD(name) if (!(name = reinterpret_cast<PFN_vk##name>(gdpa(device, "vk" #name)))) return false;
        UPLOAD_DRIVER(LOAD)
#undef LOAD
        GetSemaphoreCounterValue = reinterpret_cast<PFN_vkGetSemaphoreCounterValue>(gdpa(device, "vkGetSemaphoreCounterValue"));
        if (!GetSemaphoreCounterValue)
            GetSemaphoreCounterValue = reinterpret_cast<PFN_vkGetSemaphoreCounterValue>(gdpa(device, "vkGetSemaphoreCounterValueKHR"));
        WaitSemaphores = reinterpret_cast<PFN_vkWaitSemaphores>(gdpa(device, "vkWaitSemaphores"));
        if (!WaitSemaphores) WaitSemaphores = reinterpret_cast<PFN_vkWaitSemaphores>(gdpa(device, "vkWaitSemaphoresKHR"));
        return GetSemaphoreCounterValue && WaitSemaphores;
    }
};
#undef UPLOAD_DRIVER

// KHR spellings have their own slots: a non-null entry must never make
// a missing core or extension entry appear available to the guest.
#define UPLOAD_HOOKS(X) \
    X(CreateBuffer) X(DestroyBuffer) X(CreateImage) X(DestroyImage) \
    X(GetBufferMemoryRequirements2) X(GetBufferMemoryRequirements2KHR) X(GetDeviceBufferMemoryRequirements) \
    X(GetDeviceBufferMemoryRequirementsKHR) X(AllocateMemory) X(FreeMemory) \
    X(BindBufferMemory) X(BindBufferMemory2) X(BindBufferMemory2KHR) \
    X(BindImageMemory) X(BindImageMemory2) X(BindImageMemory2KHR) \
    X(MapMemory) X(MapMemory2) X(MapMemory2KHR) X(UnmapMemory) X(UnmapMemory2) X(UnmapMemory2KHR) \
    X(FlushMappedMemoryRanges) X(InvalidateMappedMemoryRanges) \
    X(AllocateCommandBuffers) X(FreeCommandBuffers) X(DestroyCommandPool) X(ResetCommandPool) \
    X(BeginCommandBuffer) X(ResetCommandBuffer) X(CmdExecuteCommands) \
    X(CmdCopyBuffer) X(CmdCopyBuffer2) X(CmdCopyBuffer2KHR) \
    X(CmdCopyBufferToImage) X(CmdCopyBufferToImage2) X(CmdCopyBufferToImage2KHR) \
    X(QueueSubmit) X(QueueSubmit2) X(QueueSubmit2KHR) X(SignalSemaphore) X(SignalSemaphoreKHR) X(SetEvent)

struct Dispatch {
#define FIELD(name) std::atomic<PFN_vk##name> name{nullptr};
    UPLOAD_HOOKS(FIELD)
#undef FIELD
};
// A vkGetInstanceProcAddr result belongs only to that instance, including
// when it is used with a device that declined uploads. Each live instance
// gets its own forwarding entry points. Excess instances simply bypass us.
constexpr size_t InstanceCount = 8;
std::array<Dispatch, InstanceCount> instanceCalls;
std::array<std::atomic_bool, InstanceCount> claimed{};

template<auto Fn, typename Type = decltype(Fn)> struct InstanceCall;
template<auto Fn, typename R, typename... Args>
struct InstanceCall<Fn, R (*)(Args...)> {
    template<size_t N> static R call(Args... args);
    template<size_t... N>
    static auto table(std::index_sequence<N...>) { return std::array{&call<N>...}; }
    static auto get(size_t slot)
    {
        static const auto calls = table(std::make_index_sequence<InstanceCount>{});
        return calls[slot - 1];
    }
};

thread_local Dispatch *callingInstance;
template<auto Fn, typename R, typename... Args>
template<size_t N>
R InstanceCall<Fn, R (*)(Args...)>::call(Args... args)
{
    struct Restore {
        Dispatch *previous;
        ~Restore() { callingInstance = previous; }
    } restore{callingInstance};
    callingInstance = &instanceCalls[N];
    return Fn(args...);
}

struct Device;
struct Use {
    VkDeviceMemory memory;
    uint64_t serial;
    Interval range;
};
struct Command {
    VkCommandPool pool;
    std::vector<Use> uses;
    bool failed = false;
    void clear() { uses.clear(); failed = false; }
};
struct Queue {
    VkQueue handle{};
    VkSemaphore done{};
    uint64_t submitted = 0, completed = 0;
    uint64_t waited = 0;
};
struct Reader {
    Queue *queue;
    uint64_t ticket, writes;
    Interval range;
};
struct Allocation {
    VkDeviceMemory handle{};
    VkBuffer owner{}, destination{};
    uint64_t serial = 0;
    VkDeviceSize bytes = 0, capacity = 0;
    uint8_t *shadow = nullptr, *previous = nullptr;
    bool mapped = false, bound = false;
    uint64_t written = 0;
    std::vector<Interval> valid;
    std::vector<Reader> readers;

    bool reserve(VkDeviceSize size)
    {
        bytes = size;
        // The returned range owns every page, including its last page. Both
        // Wine WOW64 and the Linux guest may share the mapping at another VA.
        const VkDeviceSize mask = VkDeviceSize(getpagesize()) - 1;
        capacity = (size + mask) & ~mask;
        void *pages = mmap(nullptr, 2 * capacity, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (pages == MAP_FAILED) return false;
        shadow = static_cast<uint8_t *>(pages);
        previous = shadow + capacity;
        return true;
    }
    ~Allocation() { if (shadow) munmap(shadow, 2 * capacity); }

    VkResult map(VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void **out)
    {
        if (mapped || flags || offset >= bytes || !size || (size != VK_WHOLE_SIZE && size > bytes - offset))
            return VK_ERROR_MEMORY_MAP_FAILED;
        mapped = true;
        *out = shadow + offset;
        return VK_SUCCESS;
    }
};

struct Source {
    VkDeviceSize size;
    Allocation *block;
};
struct Slot {
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    VkCommandBuffer cmd{};
    uint8_t *mapped{};
    uint64_t ticket = 0;
};

struct Device {
    VkDevice device{};
    Driver vk;
    Dispatch app;
    PFN_vkGetDeviceProcAddr present{};
    VkPhysicalDeviceMemoryProperties types{};
    VkPhysicalDevice physical{};
    PFN_vkGetPhysicalDeviceMemoryProperties2 memoryBudget{};
    VkQueue transfer{};
    uint32_t family = 0;
    VkSemaphore written{};
    VkCommandPool pool{};
    std::array<Slot, SlotCount> slots{};
    uint64_t submitted = 0, completed = 0, sequence = 0;
    VkDeviceSize resident = 0, peak = 0, pinned = 0, uploaded = 0, examined = 0;
    uint64_t waits = 0, promotions = 0, submits = 0;
    bool verbose = false;

    std::mutex lock;
    std::unordered_map<VkBuffer, Source> sources;
    std::unordered_map<VkImage, VkFormat> formats;
    std::unordered_map<VkDeviceMemory, std::unique_ptr<Allocation>> allocations;
    // The registry lock protects command and queue ownership. Recording of
    // individual command buffers is externally synchronized by Vulkan.
    std::unordered_map<VkCommandBuffer, Command> commands;
    std::vector<Queue> queues;

    VkResult timeline(VkSemaphore &sem)
    {
        VkSemaphoreTypeCreateInfo type{};
        type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo create{};
        create.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        create.pNext = &type;
        VkSemaphore created{};
        auto result = vk.CreateSemaphore(device, &create, nullptr, &created);
        if (!result) sem = created;
        return result;
    }

    VkResult wait(uint64_t ticket)
    {
        if (ticket <= completed) return VK_SUCCESS;
        uint64_t value = 0;
        VkResult result = vk.GetSemaphoreCounterValue(device, written, &value);
        if (result != VK_SUCCESS) return result;
        completed = value;
        if (completed >= ticket) return VK_SUCCESS;
        VkSemaphoreWaitInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        info.semaphoreCount = 1;
        info.pSemaphores = &written;
        info.pValues = &ticket;
        ++waits;
        // The private queue never waits for the application. In particular
        // the application may still need to signal a timeline on the host.
        result = vk.WaitSemaphores(device, &info, UINT64_MAX);
        if (result == VK_SUCCESS) completed = ticket;
        return result;
    }

    bool requirements(VkBuffer buffer, VkMemoryRequirements &needs)
    {
        VkBufferMemoryRequirementsInfo2 in{};
        in.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2;
        in.buffer = buffer;
        VkMemoryDedicatedRequirements special{};
        special.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
        VkMemoryRequirements2 out{};
        out.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
        out.pNext = &special;
        vk.GetBufferMemoryRequirements2(device, &in, &out);
        needs = out.memoryRequirements;
        return !special.requiresDedicatedAllocation;
    }

    void release(Slot &slot)
    {
        if (slot.mapped) vk.UnmapMemory(device, slot.memory);
        if (slot.buffer) vk.DestroyBuffer(device, slot.buffer, nullptr);
        if (slot.memory) vk.FreeMemory(device, slot.memory, nullptr);
        slot = {};
    }

    bool allocate(const VkMemoryAllocateInfo &info, VkDeviceMemory &memory)
    {
        VkDeviceMemory created{};
        if (vk.AllocateMemory(device, &info, nullptr, &created)) return false;
        memory = created;
        return true;
    }

    bool initSlot(Slot &slot)
    {
        if (slot.mapped) return true;
        Slot tmp{};
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = SlotBytes;
        info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        if (vk.CreateBuffer(device, &info, nullptr, &tmp.buffer)) return false;
        VkMemoryRequirements needs{};
        VkMemoryAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        void *map = nullptr;
        VkCommandBufferAllocateInfo command{};
        command.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        command.commandPool = pool;
        command.commandBufferCount = 1;
        if (!requirements(tmp.buffer, needs) || needs.size > SlotBytes) { release(tmp); return false; }
        alloc.memoryTypeIndex = memoryType(types, needs.memoryTypeBits, false);
        alloc.allocationSize = needs.size;
        if (alloc.memoryTypeIndex == UINT32_MAX || !allocate(alloc, tmp.memory) ||
            vk.BindBufferMemory(device, tmp.buffer, tmp.memory, 0) ||
            vk.MapMemory(device, tmp.memory, 0, VK_WHOLE_SIZE, 0, &map) ||
            !(tmp.mapped = static_cast<uint8_t *>(map)) ||
            vk.AllocateCommandBuffers(device, &command, &tmp.cmd)) {
            release(tmp);
            return false;
        }
        slot = tmp;
        pinned += needs.size;
        return true;
    }

    bool initRing()
    {
        if (!pool) {
            VkCommandPoolCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            info.queueFamilyIndex = family;
            VkCommandPool created{};
            if (vk.CreateCommandPool(device, &info, nullptr, &created)) return false;
            pool = created;
        }
        if (!written && timeline(written)) return false;
        // One slot suffices for forward progress, even under pressure.
        return initSlot(slots.front());
    }

    bool room(uint32_t type, VkDeviceSize bytes) const
    {
        const auto heap = types.memoryTypes[type].heapIndex;
        const auto size = types.memoryHeaps[heap].size;
        // Leave the bulk of VRAM to the game. With memory_budget, account
        // for its current working set as well as our own allocations.
        if (resident + bytes > size / 4) return false;
        if (!memoryBudget) return true;
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{};
        budget.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
        VkPhysicalDeviceMemoryProperties2 props{};
        props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
        props.pNext = &budget;
        memoryBudget(physical, &props);
        const auto available = budget.heapBudget[heap];
        const auto used = budget.heapUsage[heap];
        return available > used && available - used >= bytes + std::min<VkDeviceSize>(128 * MiB, size / 16);
    }

    bool promote(const VkMemoryAllocateInfo &request, VkDeviceMemory *out);
    void release(Allocation &a)
    {
        (void)wait(a.written);
        if (a.destination) vk.DestroyBuffer(device, a.destination, nullptr);
        if (a.handle) vk.FreeMemory(device, a.handle, nullptr);
    }
    // Only the explicit device teardown can call into the ICD. At process
    // exit a title may have abandoned live devices and unloaded the driver.
    void shutdown()
    {
        for (auto &entry : allocations) release(*entry.second);
        if (written) (void)wait(submitted);
        if (pool) vk.DestroyCommandPool(device, pool, nullptr);
        for (auto &slot : slots) release(slot);
        if (written) vk.DestroySemaphore(device, written, nullptr);
        for (auto &queue : queues) if (queue.done) vk.DestroySemaphore(device, queue.done, nullptr);
        if (promotions || verbose)
            std::fprintf(stderr, "READY_VK_UPLOAD allocations=%llu peak=%llu ring=%llu examined=%llu uploaded=%llu batches=%llu waits=%llu submits=%llu\n",
                         (unsigned long long)promotions, (unsigned long long)peak, (unsigned long long)pinned,
                         (unsigned long long)examined, (unsigned long long)uploaded, (unsigned long long)submitted,
                         (unsigned long long)waits, (unsigned long long)submits);
    }
};

bool Device::promote(const VkMemoryAllocateInfo &request, VkDeviceMemory *out)
{
    auto buffer = dedicated(request, types);
    auto src = sources.find(buffer);
    if (!buffer || src == sources.end() || src->second.block || request.allocationSize > MaxResident - resident) return false;
    VkMemoryRequirements original{};
    const VkDeviceSize mask = VkDeviceSize(getpagesize()) - 1;
    if (!requirements(buffer, original) || original.size > request.allocationSize ||
        (original.size != request.allocationSize && ((original.size + mask) & ~mask) != request.allocationSize) ||
        !(original.memoryTypeBits & (1u << request.memoryTypeIndex))) return false;

    // Leave the public buffer's usage, sharing mode, ownership and memory
    // requirements untouched. Only this private alias can write its backing.
    auto block = std::make_unique<Allocation>();
    block->owner = buffer;
    block->serial = ++sequence;
    if (!block->reserve(request.allocationSize)) return false;
    VkBufferCreateInfo alias{};
    alias.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    alias.size = src->second.size;
    alias.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vk.CreateBuffer(device, &alias, nullptr, &block->destination)) return false;
    VkMemoryRequirements needs{};
    VkMemoryAllocateInfo local{};
    local.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    local.allocationSize = request.allocationSize;
    // Keep allocation flags and priority. The private alias requires ordinary
    // memory, so the public dedicated-allocation pNext stays above this layer.
    VkMemoryAllocateFlagsInfo flags{};
    VkMemoryPriorityAllocateInfoEXT priority{};
    for (auto *p = static_cast<const VkBaseInStructure *>(request.pNext); p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO) {
            flags = *reinterpret_cast<const VkMemoryAllocateFlagsInfo *>(p);
            flags.pNext = local.pNext;
            local.pNext = &flags;
        } else if (p->sType == VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT) {
            priority = *reinterpret_cast<const VkMemoryPriorityAllocateInfoEXT *>(p);
            priority.pNext = local.pNext;
            local.pNext = &priority;
        }
    }
    if (!requirements(block->destination, needs) || needs.size > request.allocationSize ||
        (local.memoryTypeIndex = memoryType(types, original.memoryTypeBits & needs.memoryTypeBits, true)) == UINT32_MAX ||
        !room(local.memoryTypeIndex, local.allocationSize) || !allocate(local, block->handle) ||
        vk.BindBufferMemory(device, block->destination, block->handle, 0) || !initRing()) {
        release(*block);
        return false;
    }
    try {
        auto slot = allocations.try_emplace(block->handle);
        if (!slot.second) { release(*block); return false; }
        src->second.block = block.get();
        *out = block->handle;
        slot.first->second = std::move(block);
    } catch (const std::bad_alloc &) {
        release(*block);
        return false;
    }
    ++promotions;
    resident += request.allocationSize;
    peak = std::max(peak, resident);
    if (verbose || promotions == 1)
        std::fprintf(stderr, "READY_VK_UPLOAD dedicated=%llu resident=%llu memory_type=%u\n",
                     (unsigned long long)request.allocationSize, (unsigned long long)resident, local.memoryTypeIndex);
    return true;
}

// The writer queue is private. A slot may be recycled as soon as its transfer
// is complete, independently of any stale or not-yet-signalled game fence.
struct Batch {
    Device &d;
    Slot *slot = nullptr;
    VkDeviceSize filled = 0;
    uint64_t required = 0;
    std::array<VkBufferCopy, 256> copies;
    std::array<Allocation *, 256> targets;
    uint32_t count = 0;

    explicit Batch(Device &device) : d(device) {}

    VkResult flush()
    {
        if (!count) return VK_SUCCESS;
        auto cmd = slot->cmd;
        VkResult result = d.vk.ResetCommandBuffer(cmd, 0);
        if (result != VK_SUCCESS) return result;
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if ((result = d.vk.BeginCommandBuffer(cmd, &begin))) return result;
        // The same bytes may be revised by a later host signal before the
        // earlier transfer has finished. Order writes on the private queue.
        VkMemoryBarrier order{};
        order.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        order.srcAccessMask = order.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        if (d.submitted) d.vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                 0, 1, &order, 0, nullptr, 0, nullptr);
        for (uint32_t i = 0, end; i < count; i = end) {
            for (end = i + 1; end < count && targets[end] == targets[i]; ++end) {}
            d.vk.CmdCopyBuffer(cmd, slot->buffer, targets[i]->destination, end - i, copies.data() + i);
        }
        if ((result = d.vk.EndCommandBuffer(cmd))) return result;
        const uint64_t ticket = d.submitted + 1;
        VkTimelineSemaphoreSubmitInfo timeline{};
        timeline.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        timeline.signalSemaphoreValueCount = 1;
        timeline.pSignalSemaphoreValues = &ticket;
        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.pNext = &timeline;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &d.written;
        if ((result = d.vk.QueueSubmit(d.transfer, 1, &submit, VK_NULL_HANDLE))) return result;
        required = slot->ticket = d.submitted = ticket;
        d.uploaded += filled;
        for (uint32_t i = 0; i < count; ++i) {
            const auto &copy = copies[i];
            auto &a = *targets[i];
            a.written = ticket;
            std::memcpy(a.previous + copy.dstOffset, slot->mapped + copy.srcOffset, copy.size);
        }
        count = 0;
        filled = 0;
        slot = nullptr;
        return VK_SUCCESS;
    }

    VkResult write(Allocation &a, Interval range)
    {
        while (range.begin < range.end) {
            if (!slot) {
                // Grow only on demand. A device with insufficient remaining DMA
                // space can keep making progress through slot zero.
                const auto capacity = std::clamp<VkDeviceSize>(d.resident / (2 * SlotBytes), 1, SlotCount);
                slot = &d.slots[d.submitted % capacity];
                if (!slot->mapped && !d.initSlot(*slot)) slot = &d.slots.front();
                if (auto result = d.wait(slot->ticket)) return result;
            }
            const auto bytes = std::min(range.end - range.begin, SlotBytes - filled);
            std::memcpy(slot->mapped + filled, a.shadow + range.begin, bytes);
            copies[count] = {filled, range.begin, bytes};
            targets[count++] = &a;
            range.begin += bytes;
            filled += bytes;
            if (filled == SlotBytes || count == copies.size()) {
                if (auto result = flush()) return result;
            }
        }
        return VK_SUCCESS;
    }

    // Only an application host write can change the contents. If another
    // queue still reads an overlapping range, even identical neighbouring
    // bytes must not be written. Otherwise coalesce at cache-line granularity.
    VkResult changed(Allocation &a, Interval range, bool exact)
    {
        const auto first = range.begin, end = range.end;
        if (!exact && !contains(a.valid, range)) return write(a, range);
        if (!std::memcmp(a.previous + first, a.shadow + first, end - first)) return VK_SUCCESS;
        VkDeviceSize start = end;
        for (auto pos = first; pos < end;) {
            const auto n = std::min<VkDeviceSize>(end - pos, 64);
            const bool equal = !std::memcmp(a.previous + pos, a.shadow + pos, n);
            if (equal) {
                if (start != end) {
                    if (auto result = write(a, {start, pos})) return result;
                    start = end;
                }
            } else if (!exact) {
                if (start == end) start = pos;
            } else {
                for (auto i = pos; i < pos + n; ++i) {
                    if (a.previous[i] != a.shadow[i]) {
                        if (start == end) start = i;
                    } else if (start != end) {
                        if (auto result = write(a, {start, i})) return result;
                        start = end;
                    }
                }
            }
            pos += n;
        }
        return start == end ? VK_SUCCESS : write(a, {start, end});
    }

    VkResult prepare(Allocation &a, const std::vector<Interval> &ranges)
    {
        required = std::max(required, a.written);
        std::vector<Interval> busy;
        for (const auto &reader : a.readers) include(busy, reader.range);
        auto cursor = busy.begin();
        for (auto range : ranges) {
            d.examined += range.end - range.begin;
            while (cursor != busy.end() && cursor->end <= range.begin) ++cursor;
            for (auto it = cursor; it != busy.end(); ++it) {
                const auto &read = *it;
                if (read.begin >= range.end) break;
                if (!read.overlaps(range)) continue;
                if (range.begin < read.begin) {
                    if (auto result = changed(a, {range.begin, read.begin}, false)) return result;
                }
                const auto stop = std::min(read.end, range.end);
                if (auto result = changed(a, {std::max(range.begin, read.begin), stop}, true)) return result;
                range.begin = stop;
            }
            if (range.begin < range.end) {
                if (auto result = changed(a, range, false)) return result;
            }
        }
        return VK_SUCCESS;
    }
};

using Reads = std::unordered_map<Allocation *, std::vector<Interval>>;

VkResult retire(Device &d)
{
    for (auto &q : d.queues) {
        if (q.completed >= q.submitted) continue;
        uint64_t value = 0;
        if (auto result = d.vk.GetSemaphoreCounterValue(d.device, q.done, &value)) return result;
        q.completed = value;
    }
    return VK_SUCCESS;
}

void prune(Allocation &a)
{
    a.readers.erase(std::remove_if(a.readers.begin(), a.readers.end(), [](const Reader &r) {
        return r.ticket <= r.queue->completed;
    }), a.readers.end());
}

VkResult stage(Device &d, const Reads &reads, uint64_t &required)
{
    Batch batch(d);
    for (const auto &entry : reads) {
        auto &a = *entry.first;
        prune(a);
        a.readers.reserve(a.readers.size() + entry.second.size());
        a.valid.reserve(a.valid.size() + entry.second.size());
        if (auto result = batch.prepare(a, entry.second)) return result;
    }
    if (auto result = batch.flush()) return result;
    for (const auto &entry : reads)
        for (auto range : entry.second) include(entry.first->valid, range);
    required = batch.required;
    return VK_SUCCESS;
}

// A host can signal an event/timeline after queue submission. Refresh only
// outstanding reads and finish those private transfers before releasing it.
VkResult refreshReaders(Device &d, const Queue *signallingQueue)
{
    if (d.allocations.empty()) return VK_SUCCESS;
    const auto pending = [signallingQueue](const Queue &q) {
        return &q != signallingQueue && q.submitted != q.completed;
    };
    if (std::none_of(d.queues.begin(), d.queues.end(), pending)) return VK_SUCCESS;
    try {
        if (auto result = retire(d)) return result;
        Reads reads;
        for (const auto &entry : d.allocations) {
            auto &a = *entry.second;
            prune(a);
            for (const auto &reader : a.readers)
                if (reader.queue != signallingQueue) include(reads[&a], reader.range);
        }
        uint64_t required = 0;
        if (!reads.empty())
            if (auto result = stage(d, reads, required)) return result;
        // The extra completion is needed only for a post-submit revision.
        // On the ordinary path the read queue already waits for its writes.
        for (const auto &entry : reads) {
            for (const auto &r : entry.first->readers) {
                if (r.queue != signallingQueue && entry.first->written > r.writes)
                    return d.wait(required);
            }
        }
        return VK_SUCCESS;
    } catch (const std::bad_alloc &) { return VK_ERROR_OUT_OF_HOST_MEMORY; }
}

VkResult beforeHostSignal(Device &d)
{
    std::lock_guard guard(d.lock);
    return refreshReaders(d, nullptr);
}

std::shared_mutex registry;
std::vector<std::unique_ptr<Device>> active;

struct Owner {
    Device *device{};
    Command *command{};
    Queue *queue{};
};

Owner owner(VkDevice device)
{
    std::shared_lock guard(registry);
    for (auto &d : active) if (d->device == device) return {d.get()};
    return {};
}

Owner owner(VkQueue queue)
{
    std::shared_lock guard(registry);
    for (auto &d : active) for (auto &q : d->queues)
        if (q.handle == queue) return {d.get(), nullptr, &q};
    return {};
}

Owner owner(VkCommandBuffer command)
{
    std::shared_lock guard(registry);
    for (auto &d : active) {
        auto it = d->commands.find(command);
        if (it != d->commands.end()) return {d.get(), &it->second};
    }
    return {};
}

// Calls obtained from vkGetInstanceProcAddr can target a different device,
// even a device without staging. Preserve that loader trampoline in this case.
#define ENTRY(handle, name) \
    auto where = owner(handle); \
    Device *d = where.device; \
    auto next = d ? d->app.name.load(std::memory_order_relaxed) : nullptr; \
    if (!next && d && d->present) next = reinterpret_cast<PFN_vk##name>(d->present(d->device, "vk" #name)); \
    if (!next && callingInstance) next = callingInstance->name.load(std::memory_order_relaxed)

VkResult VKAPI_CALL hookCreateBuffer(VkDevice device, const VkBufferCreateInfo *info,
                                      const VkAllocationCallbacks *allocator, VkBuffer *buffer)
{
    ENTRY(device, CreateBuffer);
    auto result = next(device, info, allocator, buffer);
    if (d && !result && !allocator && source(*info)) {
        try {
            std::lock_guard guard(d->lock);
            d->sources.emplace(*buffer, Source{info->size, nullptr});
        } catch (const std::bad_alloc &) {} // Ordinary driver allocation.
    }
    return result;
}

void VKAPI_CALL hookDestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks *allocator)
{
    ENTRY(device, DestroyBuffer);
    if (d) {
        std::lock_guard guard(d->lock);
        auto it = d->sources.find(buffer);
        if (it != d->sources.end()) {
            if (it->second.block) it->second.block->owner = VK_NULL_HANDLE;
            d->sources.erase(it);
        }
    }
    next(device, buffer, allocator);
}

VkResult VKAPI_CALL hookCreateImage(VkDevice device, const VkImageCreateInfo *info,
                                     const VkAllocationCallbacks *allocator, VkImage *image)
{
    ENTRY(device, CreateImage);
    auto result = next(device, info, allocator, image);
    if (d && !result && (info->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        try {
            std::lock_guard guard(d->lock);
            d->formats.emplace(*image, info->format);
        } catch (const std::bad_alloc &) {} // Use the rest of the source.
    }
    return result;
}

void VKAPI_CALL hookDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks *allocator)
{
    ENTRY(device, DestroyImage);
    if (d) { std::lock_guard guard(d->lock); d->formats.erase(image); }
    next(device, image, allocator);
}

// Tell allocators such as VMA about the preference. Never turn a preference
// into a requirement. Unknown heaps and suballocations remain driver-owned.
void preferDedicated(Device &d, VkMemoryRequirements2 *out)
{
    const auto &r = out->memoryRequirements;
    if (r.size < MinBytes || r.size > MaxBytes || memoryType(d.types, r.memoryTypeBits, true) == UINT32_MAX ||
        memoryType(d.types, r.memoryTypeBits, false) == UINT32_MAX) return;
    for (auto *p = static_cast<VkBaseOutStructure *>(out->pNext); p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS)
            reinterpret_cast<VkMemoryDedicatedRequirements *>(p)->prefersDedicatedAllocation = VK_TRUE;
}

#define BUFFER_REQUIREMENTS(name) \
void VKAPI_CALL hook##name(VkDevice device, const VkBufferMemoryRequirementsInfo2 *info, VkMemoryRequirements2 *out) \
{ \
    ENTRY(device, name); \
    next(device, info, out); \
    if (d && out->pNext) { \
        std::lock_guard guard(d->lock); \
        if (d->sources.count(info->buffer)) preferDedicated(*d, out); \
    } \
}
BUFFER_REQUIREMENTS(GetBufferMemoryRequirements2)
BUFFER_REQUIREMENTS(GetBufferMemoryRequirements2KHR)
#undef BUFFER_REQUIREMENTS

#define DEVICE_REQUIREMENTS(name) \
void VKAPI_CALL hook##name(VkDevice device, const VkDeviceBufferMemoryRequirements *info, VkMemoryRequirements2 *out) \
{ \
    ENTRY(device, name); \
    next(device, info, out); \
    if (d && out->pNext && source(*info->pCreateInfo)) preferDedicated(*d, out); \
}
DEVICE_REQUIREMENTS(GetDeviceBufferMemoryRequirements)
DEVICE_REQUIREMENTS(GetDeviceBufferMemoryRequirementsKHR)
#undef DEVICE_REQUIREMENTS

VkResult VKAPI_CALL hookAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info,
                                        const VkAllocationCallbacks *allocator, VkDeviceMemory *memory)
{
    ENTRY(device, AllocateMemory);
    if (d && !allocator && info->pNext && info->allocationSize >= MinBytes) {
        try {
            std::lock_guard guard(d->lock);
            if (d->promote(*info, memory)) return VK_SUCCESS;
        } catch (const std::bad_alloc &) {} // No binding committed yet.
    }
    return next(device, info, allocator, memory);
}

void VKAPI_CALL hookFreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *allocator)
{
    ENTRY(device, FreeMemory);
    if (d) {
        std::lock_guard guard(d->lock);
        auto it = d->allocations.find(memory);
        if (it != d->allocations.end()) {
            Allocation &a = *it->second;
            auto src = d->sources.find(a.owner);
            if (src != d->sources.end()) src->second.block = nullptr;
            d->resident -= a.bytes;
            d->release(a);
            d->allocations.erase(it);
            return;
        }
    }
    next(device, memory, allocator);
}

bool validBinding(Device &d, VkDeviceMemory memory, VkBuffer buffer, VkDeviceSize offset)
{
    auto it = d.allocations.find(memory);
    return it == d.allocations.end() || (!offset && buffer && it->second->owner == buffer);
}

VkResult VKAPI_CALL hookBindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
    ENTRY(device, BindBufferMemory);
    if (d) {
        std::lock_guard guard(d->lock);
        if (!validBinding(*d, memory, buffer, offset)) return VK_ERROR_UNKNOWN;
    }
    const auto result = next(device, buffer, memory, offset);
    if (d && !result) {
        std::lock_guard guard(d->lock);
        auto it = d->allocations.find(memory);
        if (it != d->allocations.end()) it->second->bound = true;
    }
    return result;
}

VkResult VKAPI_CALL hookBindImageMemory(VkDevice device, VkImage image, VkDeviceMemory memory, VkDeviceSize offset)
{
    ENTRY(device, BindImageMemory);
    if (d) {
        std::lock_guard guard(d->lock);
        if (!validBinding(*d, memory, VK_NULL_HANDLE, offset)) return VK_ERROR_UNKNOWN;
    }
    return next(device, image, memory, offset);
}

// A dedicated allocation is only a candidate until binding succeeds. An
// application can abandon it and bind ordinary memory to the same buffer.
template<typename Bind, typename Call>
VkResult bindMany(Device *d, Call next, VkDevice device, uint32_t count, const Bind *info)
{
    if (!d) return next(device, count, info);
    constexpr bool buffers = std::is_same_v<Bind, VkBindBufferMemoryInfo>;
    {
        std::lock_guard guard(d->lock);
        for (uint32_t i = 0; i < count; ++i) {
            VkBuffer buffer{};
            if constexpr (buffers) buffer = info[i].buffer;
            if (!validBinding(*d, info[i].memory, buffer, info[i].memoryOffset)) return VK_ERROR_UNKNOWN;
        }
    }
    const auto result = next(device, count, info);
    if constexpr (buffers) {
        std::lock_guard guard(d->lock);
        for (uint32_t i = 0; i < count; ++i) {
            auto it = d->allocations.find(info[i].memory);
            if (it == d->allocations.end()) continue;
            bool bound = (result == VK_SUCCESS);
            for (auto *p = static_cast<const VkBaseInStructure *>(info[i].pNext); !bound && p; p = p->pNext) {
                if (p->sType == VK_STRUCTURE_TYPE_BIND_MEMORY_STATUS) {
                    auto *status = reinterpret_cast<const VkBindMemoryStatus *>(p)->pResult;
                    bound = status && *status == VK_SUCCESS;
                }
            }
            it->second->bound = bound;
        }
    }
    return result;
}

#define BIND_MANY(name, type) \
VkResult VKAPI_CALL hook##name(VkDevice device, uint32_t count, const type *info) \
{ \
    ENTRY(device, name); \
    return bindMany(d, next, device, count, info); \
}
BIND_MANY(BindBufferMemory2, VkBindBufferMemoryInfo)
BIND_MANY(BindBufferMemory2KHR, VkBindBufferMemoryInfo)
BIND_MANY(BindImageMemory2, VkBindImageMemoryInfo)
BIND_MANY(BindImageMemory2KHR, VkBindImageMemoryInfo)
#undef BIND_MANY

VkResult VKAPI_CALL hookMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
                                   VkDeviceSize size, VkMemoryMapFlags flags, void **out)
{
    ENTRY(device, MapMemory);
    if (d) {
        std::lock_guard guard(d->lock);
        auto it = d->allocations.find(memory);
        if (it != d->allocations.end()) return it->second->map(offset, size, flags, out);
    }
    return next(device, memory, offset, size, flags, out);
}

#define MAP2(name) \
VkResult VKAPI_CALL hook##name(VkDevice device, const VkMemoryMapInfo *info, void **out) \
{ \
    ENTRY(device, name); \
    if (d) { \
        std::lock_guard guard(d->lock); \
        auto it = d->allocations.find(info->memory); \
        if (it != d->allocations.end()) return it->second->map(info->offset, info->size, info->flags, out); \
    } \
    return next(device, info, out); \
}
MAP2(MapMemory2)
MAP2(MapMemory2KHR)
#undef MAP2

bool unmap(Device &d, VkDeviceMemory memory)
{
    std::lock_guard guard(d.lock);
    auto it = d.allocations.find(memory);
    if (it == d.allocations.end()) return false;
    it->second->mapped = false; // The shadow survives unmap until the allocation dies.
    return true;
}

void VKAPI_CALL hookUnmapMemory(VkDevice device, VkDeviceMemory memory)
{
    ENTRY(device, UnmapMemory);
    if (!d || !unmap(*d, memory)) next(device, memory);
}

#define UNMAP2(name) \
VkResult VKAPI_CALL hook##name(VkDevice device, const VkMemoryUnmapInfo *info) \
{ \
    ENTRY(device, name); \
    return d && unmap(*d, info->memory) ? VK_SUCCESS : next(device, info); \
}
UNMAP2(UnmapMemory2)
UNMAP2(UnmapMemory2KHR)
#undef UNMAP2

template<typename Call>
VkResult mappedRanges(Device *d, Call next, VkDevice device, uint32_t count, const VkMappedMemoryRange *ranges)
{
    if (!d) return next(device, count, ranges);
    std::vector<VkMappedMemoryRange> ordinary;
    bool filtered = false;
    try {
        std::lock_guard guard(d->lock);
        if (!d->allocations.empty()) {
            for (uint32_t i = 0; i < count; ++i) {
                if (d->allocations.count(ranges[i].memory)) {
                    if (!filtered) ordinary.assign(ranges, ranges + i);
                    filtered = true;
                } else if (filtered) ordinary.push_back(ranges[i]);
            }
        }
    } catch (const std::bad_alloc &) { return VK_ERROR_OUT_OF_HOST_MEMORY; }
    if (!filtered) return next(device, count, ranges);
    return ordinary.empty() ? VK_SUCCESS : next(device, uint32_t(ordinary.size()), ordinary.data());
}

VkResult VKAPI_CALL hookFlushMappedMemoryRanges(VkDevice device, uint32_t count, const VkMappedMemoryRange *ranges)
{
    ENTRY(device, FlushMappedMemoryRanges);
    return mappedRanges(d, next, device, count, ranges);
}

VkResult VKAPI_CALL hookInvalidateMappedMemoryRanges(VkDevice device, uint32_t count, const VkMappedMemoryRange *ranges)
{
    ENTRY(device, InvalidateMappedMemoryRanges);
    return mappedRanges(d, next, device, count, ranges);
}

VkResult VKAPI_CALL hookAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo *info,
                                               VkCommandBuffer *commands)
{
    ENTRY(device, AllocateCommandBuffers);
    auto result = next(device, info, commands);
    if (!d || result != VK_SUCCESS) return result;
    std::unique_lock guard(registry);
    try {
        for (uint32_t i = 0; i < info->commandBufferCount; ++i)
            d->commands.emplace(commands[i], Command{info->commandPool, {}, false});
    } catch (const std::bad_alloc &) {
        for (uint32_t i = 0; i < info->commandBufferCount; ++i) d->commands.erase(commands[i]);
        guard.unlock();
        const auto free = reinterpret_cast<PFN_vkFreeCommandBuffers>(d->vk.resolve(device, "vkFreeCommandBuffers"));
        free(device, info->commandPool, info->commandBufferCount, commands);
        std::fill_n(commands, info->commandBufferCount, VkCommandBuffer{});
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    return result;
}

void VKAPI_CALL hookFreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t count,
                                        const VkCommandBuffer *commands)
{
    ENTRY(device, FreeCommandBuffers);
    if (d) {
        std::unique_lock guard(registry);
        for (uint32_t i = 0; i < count; ++i) d->commands.erase(commands[i]);
    }
    next(device, pool, count, commands);
}

void VKAPI_CALL hookDestroyCommandPool(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks *allocator)
{
    ENTRY(device, DestroyCommandPool);
    if (d) {
        std::unique_lock guard(registry);
        for (auto it = d->commands.begin(); it != d->commands.end();) {
            if (it->second.pool == pool) it = d->commands.erase(it);
            else ++it;
        }
    }
    next(device, pool, allocator);
}

VkResult VKAPI_CALL hookResetCommandPool(VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags)
{
    ENTRY(device, ResetCommandPool);
    const auto result = next(device, pool, flags);
    if (d && !result) {
        std::shared_lock guard(registry);
        for (auto &entry : d->commands)
            if (entry.second.pool == pool) entry.second.clear();
    }
    return result;
}

VkResult VKAPI_CALL hookBeginCommandBuffer(VkCommandBuffer command, const VkCommandBufferBeginInfo *info)
{
    ENTRY(command, BeginCommandBuffer);
    const auto result = next(command, info);
    if (where.command && !result) where.command->clear();
    return result;
}

VkResult VKAPI_CALL hookResetCommandBuffer(VkCommandBuffer command, VkCommandBufferResetFlags flags)
{
    ENTRY(command, ResetCommandBuffer);
    const auto result = next(command, flags);
    if (where.command && !result) where.command->clear();
    return result;
}

void VKAPI_CALL hookCmdExecuteCommands(VkCommandBuffer command, uint32_t count, const VkCommandBuffer *secondary)
{
    ENTRY(command, CmdExecuteCommands);
    if (d) {
        auto &record = *where.command;
        try {
            std::shared_lock guard(registry);
            for (uint32_t i = 0; i < count; ++i) {
                auto it = d->commands.find(secondary[i]);
                if (it == d->commands.end() || it->second.failed || command == secondary[i]) { record.failed = true; break; }
                const auto &uses = it->second.uses;
                record.uses.insert(record.uses.end(), uses.begin(), uses.end());
            }
        } catch (const std::bad_alloc &) { record.failed = true; }
    }
    next(command, count, secondary);
}

void record(Command &command, const Allocation &a, Interval range)
{
    if (range.begin >= range.end) return;
    if (!command.uses.empty()) {
        auto &last = command.uses.back();
        if (last.serial == a.serial && last.range.begin <= range.end && range.begin <= last.range.end) {
            last.range.begin = std::min(last.range.begin, range.begin);
            last.range.end = std::max(last.range.end, range.end);
            return;
        }
    }
    try { command.uses.push_back({a.handle, a.serial, range}); }
    catch (const std::bad_alloc &) { command.failed = true; }
}

template<typename Region>
void recordBuffer(Owner where, VkBuffer src, uint32_t count, const Region *regions)
{
    if (!where.device) return;
    auto &d = *where.device;
    std::lock_guard guard(d.lock);
    const auto found = d.sources.find(src);
    if (found == d.sources.end() || !found->second.block || !found->second.block->bound) return;
    const auto limit = found->second.size;
    for (uint32_t i = 0; i < count; ++i) {
        auto start = regions[i].srcOffset;
        if (start < limit)
            record(*where.command, *found->second.block, {start, start + std::min(limit - start, regions[i].size)});
    }
}

template<typename Region>
void recordImage(Owner where, VkBuffer src, VkImage dst, uint32_t count, const Region *regions)
{
    if (!where.device) return;
    auto &d = *where.device;
    std::lock_guard guard(d.lock);
    const auto found = d.sources.find(src);
    if (found == d.sources.end() || !found->second.block || !found->second.block->bound) return;
    auto image = d.formats.find(dst);
    const auto format = vk::Format(image == d.formats.end() ? VK_FORMAT_UNDEFINED : image->second);
    const auto limit = found->second.size;
    const auto bytes = vk::blockSize(format);
    const auto block = vk::blockExtent(format);
    for (uint32_t i = 0; i < count; ++i) {
        ImageRows layout{};
        auto range = footprint(regions[i], limit, block, bytes, &layout);
        if constexpr (std::is_same_v<Region, VkBufferImageCopy2>) {
            if (regions[i].pNext) { range.end = limit; layout = {}; }
        }
        // Bounded metadata even for unusually tall or layered images. Tight
        // layouts, the common case, always generate one interval.
        if (!layout.slices || (layout.width == layout.stride && layout.rows == layout.height) ||
            layout.slices > 16384 / layout.height) {
            record(*where.command, *found->second.block, range);
            continue;
        }
        for (VkDeviceSize layer = 0; layer < layout.slices; ++layer) {
            const auto base = range.begin + layer * layout.rows * layout.stride;
            if (layout.width == layout.stride) {
                record(*where.command, *found->second.block, {base, base + layout.height * layout.width});
                continue;
            }
            for (VkDeviceSize row = 0; row < layout.height; ++row) {
                const auto start = base + row * layout.stride;
                record(*where.command, *found->second.block, {start, start + layout.width});
            }
        }
    }
}

void VKAPI_CALL hookCmdCopyBuffer(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst, uint32_t count,
                                   const VkBufferCopy *regions)
{
    ENTRY(cmd, CmdCopyBuffer);
    recordBuffer(where, src, count, regions);
    next(cmd, src, dst, count, regions);
}

#define COPY_BUFFER2(name) \
void VKAPI_CALL hook##name(VkCommandBuffer cmd, const VkCopyBufferInfo2 *info) \
{ \
    ENTRY(cmd, name); \
    recordBuffer(where, info->srcBuffer, info->regionCount, info->pRegions); \
    next(cmd, info); \
}
COPY_BUFFER2(CmdCopyBuffer2)
COPY_BUFFER2(CmdCopyBuffer2KHR)
#undef COPY_BUFFER2

void VKAPI_CALL hookCmdCopyBufferToImage(VkCommandBuffer cmd, VkBuffer src, VkImage dst, VkImageLayout layout,
                                         uint32_t count, const VkBufferImageCopy *regions)
{
    ENTRY(cmd, CmdCopyBufferToImage);
    recordImage(where, src, dst, count, regions);
    next(cmd, src, dst, layout, count, regions);
}

#define COPY_IMAGE2(name) \
void VKAPI_CALL hook##name(VkCommandBuffer cmd, const VkCopyBufferToImageInfo2 *info) \
{ \
    ENTRY(cmd, name); \
    recordImage(where, info->srcBuffer, info->dstImage, info->regionCount, info->pRegions); \
    next(cmd, info); \
}
COPY_IMAGE2(CmdCopyBufferToImage2)
COPY_IMAGE2(CmdCopyBufferToImage2KHR)
#undef COPY_IMAGE2

struct Sync {
    VkSemaphore waitSem{}, signalSem{};
    uint64_t required{}, ticket{};
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkTimelineSemaphoreSubmitInfo before{}, after{};
    VkSemaphoreSubmitInfo waitInfo{}, signalInfo{};

    void chain(VkSubmitInfo &wait, VkSubmitInfo &signal)
    {
        before.sType = after.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        before.waitSemaphoreValueCount = 1;
        before.pWaitSemaphoreValues = &required;
        after.signalSemaphoreValueCount = 1;
        after.pSignalSemaphoreValues = &ticket;
        wait.sType = signal.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        wait.pNext = &before;
        wait.waitSemaphoreCount = 1;
        wait.pWaitSemaphores = &waitSem;
        wait.pWaitDstStageMask = &stage;
        signal.pNext = &after;
        signal.signalSemaphoreCount = 1;
        signal.pSignalSemaphores = &signalSem;
    }

    void chain(VkSubmitInfo2 &wait, VkSubmitInfo2 &signal)
    {
        waitInfo.sType = signalInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        waitInfo.semaphore = waitSem;
        waitInfo.value = required;
        waitInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        signalInfo.semaphore = signalSem;
        signalInfo.value = ticket;
        signalInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        wait.sType = signal.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        wait.waitSemaphoreInfoCount = 1;
        wait.pWaitSemaphoreInfos = &waitInfo;
        signal.signalSemaphoreInfoCount = 1;
        signal.pSignalSemaphoreInfos = &signalInfo;
    }
};

template<typename Info>
bool signals(uint32_t count, const Info *infos)
{
    bool signal = false;
    for (uint32_t i = 0; i < count && !signal; ++i) {
        if constexpr (std::is_same_v<Info, VkSubmitInfo>) signal = infos[i].signalSemaphoreCount != 0;
        else signal = infos[i].signalSemaphoreInfoCount != 0;
    }
    return signal;
}

// One source of truth for both the Linux guest copy and the private queue.
template<typename Info>
VkResult gather(Device &d, uint32_t count, const Info *infos, Reads &reads)
{
    std::shared_lock guard(registry);
    auto add = [&](VkCommandBuffer cmd) -> VkResult {
        auto recorded = d.commands.find(cmd);
        if (recorded == d.commands.end() || recorded->second.failed) return VK_ERROR_OUT_OF_HOST_MEMORY;
        for (const Use &use : recorded->second.uses) {
            const auto entry = d.allocations.find(use.memory);
            if (entry == d.allocations.end() || entry->second->serial != use.serial) return VK_ERROR_UNKNOWN;
            include(reads[entry->second.get()], use.range);
        }
        return VK_SUCCESS;
    };
    for (uint32_t i = 0; i < count; ++i) {
        if constexpr (std::is_same_v<Info, VkSubmitInfo>) {
            for (uint32_t j = 0; j < infos[i].commandBufferCount; ++j)
                if (auto result = add(infos[i].pCommandBuffers[j])) return result;
        } else {
            for (uint32_t j = 0; j < infos[i].commandBufferInfoCount; ++j)
                if (auto result = add(infos[i].pCommandBufferInfos[j].commandBuffer)) return result;
        }
    }
    return VK_SUCCESS;
}

VkBool32 guestManaged(VkDevice device, VkDeviceMemory memory)
{
    auto *d = owner(device).device;
    if (!d) return VK_FALSE;
    std::lock_guard guard(d->lock);
    return d->allocations.count(memory) ? VK_TRUE : VK_FALSE;
}

VkResult guestRanges(VkDevice device, VkQueue queue, uint32_t count, const VkSubmitInfo *legacy,
                     const VkSubmitInfo2 *modern, void *context, ReadyVulkanUploadRead read)
{
    auto *d = owner(device).device;
    auto q = owner(queue);
    if (!d || (queue && q.device != d) || (count && !legacy && !modern)) return VK_ERROR_UNKNOWN;
    std::lock_guard guard(d->lock);
    try {
        Reads reads;
        bool publishes = !queue;
        if (count) {
            const auto result = legacy ? gather(*d, count, legacy, reads) : gather(*d, count, modern, reads);
            if (result != VK_SUCCESS) return result;
            publishes = legacy ? signals(count, legacy) : signals(count, modern);
        }
        // A host event or semaphore, or another queue's signal, can publish
        // changes to commands already submitted. Mirror the same live bytes
        // as refreshReaders(), on the guest thread where reads are allowed.
        if (publishes) {
            if (auto result = retire(*d)) return result;
            for (const auto &entry : d->allocations) {
                auto &a = *entry.second;
                prune(a);
                for (const auto &reader : a.readers)
                    if (reader.queue != q.queue) include(reads[&a], reader.range);
            }
        }
        for (const auto &entry : reads) {
            auto &a = *entry.first;
            if (!a.mapped) continue;
            for (const auto &range : entry.second)
                if (auto result = read(context, a.handle, range.begin, range.end)) return result;
        }
        return VK_SUCCESS;
    } catch (const std::bad_alloc &) { return VK_ERROR_OUT_OF_HOST_MEMORY; }
}

template<typename Info, typename Call>
VkResult submit(Owner where, Call next, VkQueue queue, uint32_t count, const Info *infos, VkFence fence)
{
    if (!where.device || !count) return next(queue, count, infos, fence);
    auto &d = *where.device;
    auto &q = *where.queue;
    std::unique_lock lock(d.lock);
    try {
        Reads reads;
        if (!d.allocations.empty()) {
            // The producer need not use the buffer. A HOST_WRITE barrier
            // and a signal on another queue can release an older consumer.
            if (signals(count, infos))
                if (auto result = refreshReaders(d, &q)) return result;
            if (auto result = gather(d, count, infos, reads)) return result;
        }
        if (reads.empty()) {
            lock.unlock();
            return next(queue, count, infos, fence);
        }
        if (count > UINT32_MAX - 2) return VK_ERROR_OUT_OF_HOST_MEMORY;
        std::vector<Info> batches(size_t(count) + 2);
        if (!q.done) {
            if (auto result = d.timeline(q.done)) return result;
        }
        if (auto result = retire(d)) return result;
        Sync sync{};
        sync.waitSem = d.written;
        sync.signalSem = q.done;
        sync.ticket = q.submitted + 1;
        if (auto result = stage(d, reads, sync.required)) return result;
        sync.chain(batches.front(), batches.back());
        std::copy_n(infos, count, batches.data() + 1);
        // Keep the game's complete wait/signal arrays, pNext chains and fence.
        // Our wait covers later transfers on this queue. The final signal tells
        // us when a later submit may safely coalesce adjacent changed bytes.
        const bool wait = sync.required > q.waited;
        for (auto &entry : reads)
            for (auto range : entry.second) entry.first->readers.push_back({&q, sync.ticket, sync.required, range});
        q.submitted = sync.ticket;
        ++d.submits;
        lock.unlock();
        const auto result = next(queue, count + 1 + unsigned(wait), batches.data() + !wait, fence);
        lock.lock();
        if (result == VK_SUCCESS) {
            q.waited = std::max(q.waited, sync.required);
        } else {
            // No application batch was accepted. The private transfers remain
            // valid, so a retry still has to wait on their write tickets.
            --q.submitted;
            for (auto &entry : reads) {
                auto &list = entry.first->readers;
                list.erase(std::remove_if(list.begin(), list.end(), [&](const Reader &r) {
                    return r.queue == &q && r.ticket == sync.ticket;
                }), list.end());
            }
        }
        return result;
    } catch (const std::bad_alloc &) { return VK_ERROR_OUT_OF_HOST_MEMORY; }
}

#define SUBMIT(name, type) \
VkResult VKAPI_CALL hook##name(VkQueue queue, uint32_t count, const type *infos, VkFence fence) \
{ \
    ENTRY(queue, name); \
    return submit(where, next, queue, count, infos, fence); \
}
SUBMIT(QueueSubmit, VkSubmitInfo)
SUBMIT(QueueSubmit2, VkSubmitInfo2)
SUBMIT(QueueSubmit2KHR, VkSubmitInfo2)
#undef SUBMIT

#define SIGNAL(name) \
VkResult VKAPI_CALL hook##name(VkDevice device, const VkSemaphoreSignalInfo *info) \
{ \
    ENTRY(device, name); \
    if (d) if (auto result = beforeHostSignal(*d)) return result; \
    return next(device, info); \
}
SIGNAL(SignalSemaphore)
SIGNAL(SignalSemaphoreKHR)
#undef SIGNAL

VkResult VKAPI_CALL hookSetEvent(VkDevice device, VkEvent event)
{
    ENTRY(device, SetEvent);
    if (d) if (auto result = beforeHostSignal(*d)) return result;
    return next(device, event);
}
#undef ENTRY

PFN_vkVoidFunction resolve(Dispatch &dispatch, const char *entry, PFN_vkVoidFunction next, uint32_t slot = 0)
{
    if (!next) return nullptr;
#define INSTALL(name) if (!std::strcmp(entry, "vk" #name)) { \
    dispatch.name.store(reinterpret_cast<PFN_vk##name>(next), std::memory_order_relaxed); \
    return reinterpret_cast<PFN_vkVoidFunction>(slot ? InstanceCall<&hook##name>::get(slot) : &hook##name); \
}
    UPLOAD_HOOKS(INSTALL)
#undef INSTALL
    return next;
}
#undef UPLOAD_HOOKS

PFN_vkVoidFunction VKAPI_CALL linuxResolver(VkDevice device, const char *name)
{
    auto *d = owner(device).device;
    return d ? resolve(d->app, name, d->vk.resolve(device, name)) : nullptr;
}

bool enabled(const char *engine)
{
    auto *choice = std::getenv("READY_VK_UPLOADS");
    return (!choice || std::strcmp(choice, "0")) && native(engine);
}

// Never share an application queue, or a queue on which presentation could
// be waiting for the game. Prefer a spare copy engine, then compute, then
// graphics. No new queue family is visible to the guest.
struct Plan {
    std::vector<VkDeviceQueueCreateInfo> queues;
    std::vector<float> priorities;
    std::vector<const char *> extensions;
    bool budget = false;
    VkDeviceCreateInfo create{};
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline{};
    uint32_t family = UINT32_MAX, index = 0;

    bool make(VkInstance instance, PFN_vkGetInstanceProcAddr gipa, VkPhysicalDevice physical,
              const VkDeviceCreateInfo &info, uint32_t api, VkPhysicalDeviceMemoryProperties &types)
    {
        if (api < VK_API_VERSION_1_1 || info.flags || !info.queueCreateInfoCount) return false;
#define GET(name) auto name = reinterpret_cast<PFN_vk##name>(gipa(instance, "vk" #name)); if (!name) return false
        GET(GetPhysicalDeviceProperties2);
        GET(GetPhysicalDeviceMemoryProperties);
        GET(GetPhysicalDeviceQueueFamilyProperties);
#undef GET
        VkPhysicalDeviceDriverProperties driver{};
        driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
        VkPhysicalDeviceProperties2 props{};
        props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        props.pNext = &driver;
        GetPhysicalDeviceProperties2(physical, &props);
        if (!supported(props.properties.deviceType, driver.driverID) || props.properties.apiVersion < VK_API_VERSION_1_2)
            return false;
        GetPhysicalDeviceMemoryProperties(physical, &types);
        if (memoryType(types, UINT32_MAX, true) == UINT32_MAX ||
            memoryType(types, UINT32_MAX, false) == UINT32_MAX) return false;

        bool hasTimeline = false;
        for (auto *p = static_cast<const VkBaseInStructure *>(info.pNext); p; p = p->pNext) {
            if (p->sType == VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO &&
                reinterpret_cast<const VkDeviceGroupDeviceCreateInfo *>(p)->physicalDeviceCount > 1) return false;
            if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
                if (!reinterpret_cast<const VkPhysicalDeviceVulkan12Features *>(p)->timelineSemaphore) return false;
                hasTimeline = true;
            }
            if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES) {
                if (!reinterpret_cast<const VkPhysicalDeviceTimelineSemaphoreFeatures *>(p)->timelineSemaphore) return false;
                hasTimeline = true;
            }
        }
        uint32_t count = 0;
        GetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        if (!count || count > 256) return false;
        std::vector<VkQueueFamilyProperties> families(count);
        GetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
        queues.assign(info.pQueueCreateInfos, info.pQueueCreateInfos + info.queueCreateInfoCount);
        std::vector<uint32_t> used(count, 0);
        for (auto &q : queues) {
            if (q.flags || q.queueFamilyIndex >= count || used[q.queueFamilyIndex]) return false;
            used[q.queueFamilyIndex] = q.pNext ? UINT32_MAX : q.queueCount;
        }
        int best = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (used[i] >= families[i].queueCount) continue;
            const auto flags = families[i].queueFlags;
            if (flags & (VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_VIDEO_ENCODE_BIT_KHR | VK_QUEUE_OPTICAL_FLOW_BIT_NV)) continue;
            const int score = flags & VK_QUEUE_GRAPHICS_BIT ? 1 : flags & VK_QUEUE_COMPUTE_BIT ? 2 :
                              flags & VK_QUEUE_TRANSFER_BIT ? 3 : 0;
            if (score > best) { best = score; family = i; }
        }
        if (family == UINT32_MAX) return false;
        index = used[family];
        if (!index) {
            VkDeviceQueueCreateInfo q{};
            q.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
            q.queueFamilyIndex = family;
            queues.push_back(q);
        }
        for (auto &q : queues) {
            if (q.queueFamilyIndex != family) continue;
            if (index) priorities.assign(q.pQueuePriorities, q.pQueuePriorities + index);
            priorities.push_back(1.0f);
            q.queueCount = index + 1;
            q.pQueuePriorities = priorities.data();
        }
        create = info;
        bool timelineExtension = false;
        for (uint32_t i = 0; i < info.enabledExtensionCount; ++i) {
            const char *name = info.ppEnabledExtensionNames[i];
            if (!std::strcmp(name, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME)) timelineExtension = true;
            if (!std::strcmp(name, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) budget = true;
        }
        // Vulkan 1.1 already supports dedicated allocations. Ask for the
        // extension spelling of the private timeline on those applications.
        if (api < VK_API_VERSION_1_2 && !timelineExtension) {
            for (uint32_t i = 0; i < info.enabledExtensionCount; ++i)
                extensions.push_back(info.ppEnabledExtensionNames[i]);
            extensions.push_back(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
            create.enabledExtensionCount = uint32_t(extensions.size());
            create.ppEnabledExtensionNames = extensions.data();
        }
        create.queueCreateInfoCount = uint32_t(queues.size());
        create.pQueueCreateInfos = queues.data();
        if (!hasTimeline) {
            timeline.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
            timeline.pNext = const_cast<void *>(info.pNext);
            timeline.timelineSemaphore = VK_TRUE;
            create.pNext = &timeline;
        }
        return true;
    }
};
} // namespace

VkResult ready_upload_create_device(VkInstance instance, PFN_vkGetInstanceProcAddr gipa, PFN_vkCreateDevice create,
                                    VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
                                    const VkAllocationCallbacks *allocator, VkDevice *device,
                                    const char *engine, uint32_t apiVersion)
{
    const auto normal = [&] { return create(physical, info, allocator, device); };
    if (allocator || !enabled(engine)) return normal();
    Plan plan;
    VkPhysicalDeviceMemoryProperties types{};
    try {
        if (!plan.make(instance, gipa, physical, *info, apiVersion, types)) return normal();
    } catch (const std::bad_alloc &) { return normal(); }
    const auto status = create(physical, &plan.create, allocator, device);
    if (status == VK_ERROR_DEVICE_LOST) return status;
    if (status != VK_SUCCESS) return normal();
    try {
        auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(instance, "vkGetDeviceProcAddr"));
        auto d = std::make_unique<Device>();
        if (!gdpa || !d->vk.load(*device, gdpa)) return VK_SUCCESS;
        d->device = *device;
        d->types = types;
        d->physical = physical;
        if (plan.budget) d->memoryBudget = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(
            gipa(instance, "vkGetPhysicalDeviceMemoryProperties2"));
        d->family = plan.family;
        d->verbose = std::getenv("READY_VK_UPLOAD_TRACE") != nullptr;
        d->vk.GetDeviceQueue(*device, plan.family, plan.index, &d->transfer);
        if (!d->transfer) return VK_SUCCESS;
        for (uint32_t i = 0; i < info->queueCreateInfoCount; ++i) {
            auto &q = info->pQueueCreateInfos[i];
            for (uint32_t j = 0; j < q.queueCount; ++j) {
                Queue state{};
                d->vk.GetDeviceQueue(*device, q.queueFamilyIndex, j, &state.handle);
                if (!state.handle || state.handle == d->transfer) return VK_SUCCESS;
                d->queues.push_back(state);
            }
        }
        if (d->verbose)
            std::fprintf(stderr, "READY_VK_UPLOAD enabled family=%u index=%u\n", plan.family, plan.index);
        std::unique_lock guard(registry);
        active.push_back(std::move(d));
    } catch (const std::bad_alloc &) {} // The device is usable without uploads.
    return VK_SUCCESS;
}

void ready_upload_release_device(VkDevice device)
{
    std::unique_ptr<Device> release;
    std::unique_lock guard(registry);
    for (auto it = active.begin(); it != active.end(); ++it) {
        if ((*it)->device != device) continue;
        release = std::move(*it);
        active.erase(it);
        break;
    }
    guard.unlock();
    if (release) release->shutdown();
}

PFN_vkVoidFunction ready_upload_device_proc(VkDevice device, const char *name, PFN_vkVoidFunction next)
{
    auto *d = owner(device).device;
    return d ? resolve(d->app, name, next) : next;
}

uint32_t ready_upload_open_instance(const char *engine, uint32_t apiVersion)
{
    if (!enabled(engine) || apiVersion < VK_API_VERSION_1_1) return 0;
    for (size_t i = 0; i < InstanceCount; ++i)
        if (!claimed[i].exchange(true)) return uint32_t(i + 1);
    return 0;
}

void ready_upload_close_instance(uint32_t slot)
{
    if (slot) claimed[slot - 1].store(false);
}

PFN_vkVoidFunction ready_upload_instance_proc(uint32_t slot, const char *name, PFN_vkVoidFunction next)
{
    return slot ? resolve(instanceCalls[slot - 1], name, next, slot) : next;
}

void ready_upload_present_resolver(VkDevice device, PFN_vkGetDeviceProcAddr resolver)
{
    if (auto *d = owner(device).device) d->present = resolver;
}

PFN_vkGetDeviceProcAddr ready_upload_linux_resolver(VkDevice device, PFN_vkGetDeviceProcAddr original)
{
    return owner(device).device ? linuxResolver : original;
}


const ReadyVulkanGuestUploads *ready_upload_guest_api(VkDevice device)
{
    static const ReadyVulkanGuestUploads api{guestManaged, guestRanges};
    const char *setting = std::getenv("READY_VK_GUEST_RANGES");
    if (setting && !std::strcmp(setting, "0")) return nullptr;
    return owner(device).device ? &api : nullptr;
}
