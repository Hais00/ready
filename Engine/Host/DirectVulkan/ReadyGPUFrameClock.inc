// SPDX-License-Identifier: GPL-3.0-only
// One graphics queue marker per present, only when requested. A marker
// measures GPU cadence, including idle gaps. It is not a GPU busy timer.
#include "ReadyGPUFrameClock.h"
#include <array>

struct ReadyGPUFrameClock {
    static constexpr unsigned slots = 16;
    VkDevice device{};
    VkQueue queue{};
    VkCommandPool pool{};
    VkQueryPool queries{};
    VkCommandBuffer commands[slots]{};
    VkFence fences[slots]{};
    uint64_t host[slots]{}, sequence[slots]{};
    unsigned head = 0, pending = 0;
    uint64_t mask = 0, previous = 0, last = 0, serial = 0, samples = 0, skipped = 0;
    double period = 0;
    bool enabled = false, valid = false;
    PFN_vkGetFenceStatus status{};
    PFN_vkResetFences reset{};
    PFN_vkQueueSubmit submit{};
    PFN_vkGetQueryPoolResults read{};
    PFN_vkWaitForFences wait{};
    PFN_vkDestroyCommandPool freePool{};
    PFN_vkDestroyQueryPool freeQueries{};
    PFN_vkDestroyFence freeFence{};

    bool setup(VkInstance instance, VkPhysicalDevice physical, uint32_t family,
               PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa) {
        auto props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(instance, "vkGetPhysicalDeviceProperties"));
        auto families = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
        if (!families || !props) return false;
        VkQueueFamilyProperties list[32]{};
        uint32_t count = 32;
        families(physical, &count, list);
        if (family >= count) return false;
        const unsigned bits = list[family].timestampValidBits;
        if (!bits || bits > 64) return false;
        mask = bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
        VkPhysicalDeviceProperties properties{};
        props(physical, &properties);
        period = properties.limits.timestampPeriod;
        if (!(period > 0)) return false;
#define FRAME_PROC(name) reinterpret_cast<PFN_##name>(gdpa(device, #name))
        status = FRAME_PROC(vkGetFenceStatus);
        reset = FRAME_PROC(vkResetFences);
        submit = FRAME_PROC(vkQueueSubmit);
        read = FRAME_PROC(vkGetQueryPoolResults);
        wait = FRAME_PROC(vkWaitForFences);
        freeFence = FRAME_PROC(vkDestroyFence);
        freePool = FRAME_PROC(vkDestroyCommandPool);
        freeQueries = FRAME_PROC(vkDestroyQueryPool);
        auto makePool = FRAME_PROC(vkCreateCommandPool);
        auto allocate = FRAME_PROC(vkAllocateCommandBuffers);
        auto makeQueries = FRAME_PROC(vkCreateQueryPool);
        auto makeFence = FRAME_PROC(vkCreateFence);
        auto begin = FRAME_PROC(vkBeginCommandBuffer);
        auto end = FRAME_PROC(vkEndCommandBuffer);
        auto clear = FRAME_PROC(vkCmdResetQueryPool);
        auto mark = FRAME_PROC(vkCmdWriteTimestamp);
#undef FRAME_PROC
        if (!status || !reset || !submit || !read || !wait || !freeFence || !freePool || !freeQueries ||
            !makePool || !allocate || !makeQueries || !makeFence || !begin || !end || !clear || !mark) return false;
        VkQueryPoolCreateInfo qc{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qc.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qc.queryCount = slots;
        if (makeQueries(device, &qc, nullptr, &queries)) { queries = {}; return false; }
        VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pc.queueFamilyIndex = family;
        if (makePool(device, &pc, nullptr, &pool)) { pool = {}; return false; }
        VkCommandBufferAllocateInfo ac{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ac.commandPool = pool;
        ac.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ac.commandBufferCount = slots;
        if (allocate(device, &ac, commands)) return false;
        for (unsigned i = 0; i < slots; ++i) {
            VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (makeFence(device, &fc, nullptr, &fences[i])) { fences[i] = {}; return false; }
            VkCommandBufferBeginInfo bc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            if (begin(commands[i], &bc)) return false;
            clear(commands[i], queries, i, 1);
            mark(commands[i], VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, i);
            if (end(commands[i])) return false;
        }
        return true;
    }

    void tick(ReadyTelemetryShared *mapping) {
        ++serial;
        // A fence protects query reuse. Reading an old, still-available
        // timestamp before its queued reset would corrupt the interval.
        while (pending) {
            const auto result = status(device, fences[head]);
            if (result == VK_NOT_READY) break;
            if (result != VK_SUCCESS) { valid = false; return; }
            uint64_t ticks = 0;
            const auto got = read(device, queries, head, 1, sizeof(ticks), &ticks, sizeof(ticks), VK_QUERY_RESULT_64_BIT);
            if (got == VK_SUCCESS) {
                const double ns = double((ticks - previous) & mask) * period;
                if (last && last + 1 == sequence[head] && ns >= 1 && ns < 1e9) {
                    ready_telemetry_record_gpu_frame(mapping, host[head], uint64_t(ns + 0.5));
                    ++samples;
                }
                last = sequence[head];
                previous = ticks;
            } else last = 0;
            if (reset(device, 1, &fences[head])) { valid = false; return; }
            head = (head + 1) % slots;
            --pending;
        }
        if (pending == slots) { ++skipped; return; }
        const unsigned slot = (head + pending) % slots;
        VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        info.commandBufferCount = 1;
        info.pCommandBuffers = &commands[slot];
        host[slot] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        sequence[slot] = serial;
        if (submit(queue, 1, &info, fences[slot])) { valid = false; return; }
        ++pending;
    }

    ~ReadyGPUFrameClock() {
        // Only teardown waits, and only for this clock's own in-flight slots.
        for (unsigned i = 0; i < pending; ++i)
            wait(device, 1, &fences[(head + i) % slots], VK_TRUE, UINT64_MAX);
        for (auto fence : fences) if (fence) freeFence(device, fence, nullptr);
        if (pool) freePool(device, pool, nullptr);
        if (queries) freeQueries(device, queries, nullptr);
        std::fprintf(stderr, "READY_GPU_CLOCK samples=%llu skipped=%llu\n",
                     (unsigned long long)samples, (unsigned long long)skipped);
    }
};

extern "C" void ready_gpu_frame_mark(ReadyGPUFrameClock **slot, ReadyTelemetryShared *mapping,
    VkInstance instance, VkPhysicalDevice physical, VkDevice device, uint32_t family, VkQueue queue,
    PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa)
{
    if (!mapping || !__atomic_load_n(&mapping->gpu_frame_enabled, __ATOMIC_ACQUIRE)) {
        if (*slot && (*slot)->enabled) {
            (*slot)->enabled = false;
            ++(*slot)->serial;
        }
        return;
    }
    if (!*slot) {
        auto *clock = new (std::nothrow) ReadyGPUFrameClock{};
        if (!clock) return;
        *slot = clock;
        clock->device = device;
        clock->queue = queue;
        clock->valid = clock->setup(instance, physical, family, gipa, gdpa);
        std::fprintf(stderr, "READY_GPU_CLOCK active=%d family=%u period_ns=%.4f\n",
                     int(clock->valid), family, clock->period);
    }
    auto &clock = **slot;
    clock.enabled = true;
    if (clock.valid && clock.queue == queue) clock.tick(mapping);
}
extern "C" void ready_gpu_frame_destroy(ReadyGPUFrameClock *clock) { delete clock; }
