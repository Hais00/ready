#include <stdio.h>
// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyDirectVulkanReadback.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { BUFFER_BYTES = 256, MAX_ALLOCATION = 8 * 1024 * 1024, MAX_WAIT_NS = 1000000000 };
static const uint32_t fill_word = UINT32_C(0x791c5ae3);

#define DEVICE_COMMANDS(X) \
    X(GetDeviceQueue) X(CreateBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(BindBufferMemory) \
    X(CreateCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(CmdFillBuffer) X(CmdPipelineBarrier) \
    X(CmdCopyBuffer) X(EndCommandBuffer) X(CreateFence) X(QueueSubmit) X(WaitForFences) X(MapMemory) \
    X(InvalidateMappedMemoryRanges) X(UnmapMemory) X(DestroyFence) X(DestroyCommandPool) X(DestroyBuffer) X(FreeMemory)

typedef struct {
    VkBuffer buffer;
    VkDeviceMemory memory;
    bool coherent;
} ReadbackBuffer;

struct ReadyDirectVulkanReadback {
#define DECLARE(name) PFN_vk##name name;
    DEVICE_COMMANDS(DECLARE)
#undef DECLARE
    PFN_vkDestroyDevice destroy_device;
    VkDevice device;
    VkFence fence;
    VkCommandPool pool;
    ReadbackBuffer source;
    ReadbackBuffer target;
};

static void destroy_buffer(const ReadyDirectVulkanReadback *probe, ReadbackBuffer buffer)
{
    if (buffer.buffer != VK_NULL_HANDLE) {
        probe->DestroyBuffer(probe->device, buffer.buffer, NULL);
    }
    if (buffer.memory != VK_NULL_HANDLE) {
        probe->FreeMemory(probe->device, buffer.memory, NULL);
    }
}

static void destroy_readback(ReadyDirectVulkanReadback *probe)
{
    if (probe->device != VK_NULL_HANDLE) {
        if (probe->fence != VK_NULL_HANDLE) {
            probe->DestroyFence(probe->device, probe->fence, NULL);
        }
        if (probe->pool != VK_NULL_HANDLE) {
            probe->DestroyCommandPool(probe->device, probe->pool, NULL);
        }
        destroy_buffer(probe, probe->target);
        destroy_buffer(probe, probe->source);
        probe->destroy_device(probe->device, NULL);
    }
    free(probe);
}

static VkResult transfer_queue_family(VkPhysicalDevice device, PFN_vkGetPhysicalDeviceQueueFamilyProperties properties,
                                      uint32_t *family)
{
    uint32_t count = 0;
    properties(device, &count, NULL);
    if (count == 0) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    VkQueueFamilyProperties *families = calloc(count, sizeof(*families));
    if (families == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const uint32_t capacity = count;
    properties(device, &count, families);
    VkResult result = VK_ERROR_FEATURE_NOT_PRESENT;
    for (uint32_t index = 0; index < count && index < capacity; ++index) {
        const VkQueueFlags transfer = VK_QUEUE_TRANSFER_BIT | VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
        if (families[index].queueCount != 0 && (families[index].queueFlags & transfer) != 0) {
            *family = index;
            result = VK_SUCCESS;
            break;
        }
    }
    free(families);
    return result;
}

static VkResult create_buffer(const ReadyDirectVulkanReadback *probe, const VkPhysicalDeviceMemoryProperties *properties,
                              VkBufferUsageFlags usage, VkMemoryPropertyFlags required, ReadbackBuffer *buffer)
{
    const VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = BUFFER_BYTES,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer created = VK_NULL_HANDLE;
    VkResult result = probe->CreateBuffer(probe->device, &info, NULL, &created);
    if (result != VK_SUCCESS) {
        return result;
    }
    buffer->buffer = created;
    VkMemoryRequirements requirements = {0};
    probe->GetBufferMemoryRequirements(probe->device, buffer->buffer, &requirements);
    if (requirements.size < BUFFER_BYTES || requirements.size > MAX_ALLOCATION) {
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    uint32_t type = VK_MAX_MEMORY_TYPES;
    for (uint32_t index = 0; index < properties->memoryTypeCount && index < VK_MAX_MEMORY_TYPES; ++index) {
        const VkMemoryPropertyFlags flags = properties->memoryTypes[index].propertyFlags;
        if ((requirements.memoryTypeBits & (UINT32_C(1) << index)) != 0 && (flags & required) == required) {
            type = index;
            break;
        }
    }
    if (type == VK_MAX_MEMORY_TYPES) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    buffer->coherent = (properties->memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    const VkMemoryAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size,
        .memoryTypeIndex = type,
    };
    VkDeviceMemory memory = VK_NULL_HANDLE;
    result = probe->AllocateMemory(probe->device, &allocation, NULL, &memory);
    if (result != VK_SUCCESS) {
        return result;
    }
    buffer->memory = memory;
    return probe->BindBufferMemory(probe->device, buffer->buffer, buffer->memory, 0);
}

static VkResult submit_readback(ReadyDirectVulkanReadback *probe, uint32_t family)
{
    VkQueue queue = VK_NULL_HANDLE;
    probe->GetDeviceQueue(probe->device, family, 0, &queue);
    if (queue == VK_NULL_HANDLE) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const VkCommandPoolCreateInfo pool = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family,
    };
    VkCommandPool created_pool = VK_NULL_HANDLE;
    VkResult result = probe->CreateCommandPool(probe->device, &pool, NULL, &created_pool);
    if (result != VK_SUCCESS) {
        return result;
    }
    probe->pool = created_pool;
    const VkCommandBufferAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = probe->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer command = VK_NULL_HANDLE;
    result = probe->AllocateCommandBuffers(probe->device, &allocation, &command);
    if (result != VK_SUCCESS) {
        return result;
    }
    const VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    result = probe->BeginCommandBuffer(command, &begin);
    if (result != VK_SUCCESS) {
        return result;
    }
    /* A distinct GPU-written value makes a missing copy detectable. */
    probe->CmdFillBuffer(command, probe->target.buffer, 0, BUFFER_BYTES, 0);
    probe->CmdFillBuffer(command, probe->source.buffer, 0, BUFFER_BYTES, fill_word);
    VkMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
    };
    probe->CmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 1, &barrier, 0, NULL, 0, NULL);
    const VkBufferCopy copy = { .size = BUFFER_BYTES };
    probe->CmdCopyBuffer(command, probe->source.buffer, probe->target.buffer, 1, &copy);
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    probe->CmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 1, &barrier, 0, NULL, 0, NULL);
    result = probe->EndCommandBuffer(command);
    if (result != VK_SUCCESS) {
        return result;
    }
    const VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence created_fence = VK_NULL_HANDLE;
    result = probe->CreateFence(probe->device, &fence, NULL, &created_fence);
    if (result != VK_SUCCESS) {
        return result;
    }
    probe->fence = created_fence;
    const VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &command,
    };
    return probe->QueueSubmit(queue, 1, &submit, probe->fence);
}

static VkResult create_probe_device(const ReadyDirectVulkanBinding *binding, uint32_t family,
                                    ReadyDirectVulkanReadback *probe)
{
    const PFN_vkGetInstanceProcAddr resolve = binding->get_instance_proc_addr;
    const VkInstance instance = binding->instance;
    PFN_vkCreateDevice create = (PFN_vkCreateDevice)resolve(instance, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr resolve_device = (PFN_vkGetDeviceProcAddr)resolve(instance, "vkGetDeviceProcAddr");
    probe->destroy_device = (PFN_vkDestroyDevice)resolve(instance, "vkDestroyDevice");
    if (create == NULL || resolve_device == NULL || probe->destroy_device == NULL) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    const VkDeviceCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue,
    };
    VkDevice device = VK_NULL_HANDLE;
    VkResult result = create(binding->physical_device, &info, NULL, &device);
    fprintf(stderr, "READY_DIRECT_VULKAN create_device family=%u result=%d\n", family, result);
    if (result != VK_SUCCESS || device == VK_NULL_HANDLE) {
        return result == VK_SUCCESS ? VK_ERROR_INITIALIZATION_FAILED : result;
    }
    probe->device = device;
#define LOAD(name) \
    probe->name = (PFN_vk##name)resolve_device(probe->device, "vk" #name); \
    if (probe->name == NULL) { \
        return VK_ERROR_INCOMPATIBLE_DRIVER; \
    }
    DEVICE_COMMANDS(LOAD)
#undef LOAD
    return VK_SUCCESS;
}

#undef DEVICE_COMMANDS

/* READY_READBACK_EVICT_MB=<n>: diagnostic. Allocate and CPU-touch n MiB of
 * DEVICE_LOCAL|HOST_VISIBLE memory in 8 MiB blocks, more than the BAR's
 * CPU-visible VRAM holds, so the kernel driver has to move earlier blocks out
 * of visible VRAM (VRAM to GTT copies on its buffer-move ring); then read
 * every block back through the CPU. */
static VkResult eviction_stress(const ReadyDirectVulkanReadback *probe, const VkPhysicalDeviceMemoryProperties *properties)
{
    const char *setting = getenv("READY_READBACK_EVICT_MB");
    const unsigned long megabytes = setting ? strtoul(setting, NULL, 10) : 0;
    if (megabytes == 0) return VK_SUCCESS;
    enum { BLOCK = 8u << 20, STRIDE = 4096 };
    const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    uint32_t type = VK_MAX_MEMORY_TYPES;
    for (uint32_t i = 0; i < properties->memoryTypeCount && i < VK_MAX_MEMORY_TYPES; ++i)
        if ((properties->memoryTypes[i].propertyFlags & wanted) == wanted) { type = i; break; }
    if (type == VK_MAX_MEMORY_TYPES) {
        fprintf(stderr, "READY_READBACK_EVICT no device-local host-visible type\n");
        return VK_SUCCESS;
    }
    const unsigned count = (unsigned)((megabytes << 20) / BLOCK);
    VkDeviceMemory *blocks = calloc(count, sizeof(*blocks));
    if (!blocks) return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkResult result = VK_SUCCESS;
    unsigned made = 0;
    for (; made < count; ++made) {
        const VkMemoryAllocateInfo allocation = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = BLOCK, .memoryTypeIndex = type};
        result = probe->AllocateMemory(probe->device, &allocation, NULL, &blocks[made]);
        if (result != VK_SUCCESS) break;
        void *mapped = NULL;
        result = probe->MapMemory(probe->device, blocks[made], 0, VK_WHOLE_SIZE, 0, &mapped);
        if (result != VK_SUCCESS) { ++made; break; }
        for (size_t offset = 0; offset < BLOCK; offset += STRIDE)
            *(volatile uint64_t *)((uint8_t *)mapped + offset) = ((uint64_t)made << 32) | offset;
        probe->UnmapMemory(probe->device, blocks[made]);
        if (made % 8 == 7) fprintf(stderr, "READY_READBACK_EVICT written=%u MiB\n", (made + 1) * 8);
    }
    unsigned bad = 0, checked = 0;
    for (unsigned i = 0; result == VK_SUCCESS && i < made; ++i) {
        void *mapped = NULL;
        if (probe->MapMemory(probe->device, blocks[i], 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) { ++bad; continue; }
        for (size_t offset = 0; offset < BLOCK; offset += STRIDE) {
            if (*(volatile uint64_t *)((uint8_t *)mapped + offset) != (((uint64_t)i << 32) | offset)) ++bad;
            ++checked;
        }
        probe->UnmapMemory(probe->device, blocks[i]);
    }
    fprintf(stderr, "READY_READBACK_EVICT type=%u blocks=%u/%u checked=%u bad=%u result=%d\n", type, made, count,
            checked, bad, result);
    for (unsigned i = 0; i < made; ++i)
        if (blocks[i] != VK_NULL_HANDLE) probe->FreeMemory(probe->device, blocks[i], NULL);
    free(blocks);
    return result == VK_SUCCESS && bad ? VK_ERROR_UNKNOWN : result;
}

/* READY_GPU_BENCH=1: diagnostic. What the GPU really sustains on this
 * platform, timed with GPU timestamps: FP32 FMA throughput, VRAM copy
 * bandwidth, and bandwidth of GPU reads from system memory (GTT, reached
 * over the host link). Results: READY_GPU_BENCH lines. */
#include <time.h>
#include <stdlib.h>
#include "ReadyGpuBenchShaders.h"
typedef struct {
    VkBuffer buffer;
    VkDeviceMemory memory;
    VkDeviceSize size;
} BenchBuffer;

/* READY_GPU_BENCH=1 or =host: what the CPU sustains writing and reading each
 * host-visible memory kind (VRAM through BAR1 when the driver exposes a
 * DEVICE_LOCAL|HOST_VISIBLE type, uncached and cached system memory), timed
 * with the host clock. Results: READY_HOST_BENCH lines. */
static uint64_t host_bench_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void host_bench(ReadyDirectVulkanReadback *probe, const VkPhysicalDeviceMemoryProperties *properties)
{
    const VkMemoryPropertyFlags DL = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, HV = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                HC = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    const struct { const char *name; VkMemoryPropertyFlags want, avoid; } kinds[] = {
        {"vram_bar1", DL | HV, 0}, {"sysmem_uncached", HV, DL | HC}, {"sysmem_cached", HV | HC, DL}};
    const size_t size = (size_t)32 << 20, read_size = (size_t)4 << 20;
    uint8_t *source = malloc(size), *sink = malloc(size);
    if (!source || !sink) { free(source); free(sink); return; }
    for (size_t i = 0; i < size; ++i) source[i] = (uint8_t)(i * 131u + 7u);
    memset(sink, 1, size);
    for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); ++k) {
        uint32_t type = VK_MAX_MEMORY_TYPES;
        for (uint32_t t = 0; t < properties->memoryTypeCount && type == VK_MAX_MEMORY_TYPES; ++t) {
            const VkMemoryPropertyFlags flags = properties->memoryTypes[t].propertyFlags;
            if ((flags & kinds[k].want) == kinds[k].want && !(flags & kinds[k].avoid)) type = t;
        }
        if (type == VK_MAX_MEMORY_TYPES) { fprintf(stderr, "READY_HOST_BENCH kind=%s absent\n", kinds[k].name); continue; }
        const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = size,
                                               .memoryTypeIndex = type};
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void *mapped = NULL;
        VkResult result = probe->AllocateMemory(probe->device, &allocate, NULL, &memory);
        if (result == VK_SUCCESS) result = probe->MapMemory(probe->device, memory, 0, VK_WHOLE_SIZE, 0, &mapped);
        if (result != VK_SUCCESS) {
            fprintf(stderr, "READY_HOST_BENCH kind=%s type=%u failed result=%d\n", kinds[k].name, type, result);
            if (memory) probe->FreeMemory(probe->device, memory, NULL);
            continue;
        }
        uint8_t *bytes = mapped;
        double best[6] = {1e30, 1e30, 1e30, 1e30, 1e30, 1e30};
        unsigned checksum = 0;
        for (int run = 0; run < 4; ++run) {
            uint64_t t0 = host_bench_now();
            memcpy(bytes, source, size);                         /* aligned sequential write */
            uint64_t t1 = host_bench_now();
            memcpy(bytes + 3, source, size - 64);                /* unaligned sequential write */
            uint64_t t2 = host_bench_now();
            volatile uint32_t *words = (volatile uint32_t *)bytes; /* scattered 4-byte stores, 64-byte stride */
            for (size_t i = 0; i < size / 4; i += 16) words[i] = (uint32_t)i;
            uint64_t t3 = host_bench_now();
            memset(bytes, 0, size);                              /* memset (DC ZVA in libc) */
            uint64_t t4 = host_bench_now();
            memcpy(sink, bytes, read_size);                      /* CPU read back */
            uint64_t t5 = host_bench_now();
            for (size_t i = 0; i < read_size; i += 4096) checksum += sink[i]; /* keeps the read */
            for (size_t i = 0; i < size; i += 256) memcpy(bytes + i, source + i, 192); /* 192 B per 256 B: constants */
            uint64_t t6 = host_bench_now();
            if (run == 0) continue;                              /* first run: page faults and patching */
            const uint64_t spans[6] = {t1 - t0, t2 - t1, t3 - t2, t4 - t3, t5 - t4, t6 - t5};
            for (int s = 0; s < 6; ++s) if (spans[s] / 1e6 < best[s]) best[s] = spans[s] / 1e6;
        }
        const double gb = (double)size / 1e9;
        fprintf(stderr, "READY_HOST_BENCH kind=%s type=%u write_seq=%.2fGB/s write_unaligned=%.2fGB/s "
                "store32_stride64=%.1fMstores/s memset=%.2fGB/s read=%.3fGB/s write_192of256=%.2fGB/s check=%u\n",
                kinds[k].name, type, gb / (best[0] / 1e3), gb / (best[1] / 1e3),
                (double)(size / 64) / 1e6 / (best[2] / 1e3), gb / (best[3] / 1e3),
                (double)read_size / 1e9 / (best[4] / 1e3), gb * 0.75 / (best[5] / 1e3), checksum);
        probe->UnmapMemory(probe->device, memory);
        probe->FreeMemory(probe->device, memory, NULL);
    }
    free(source);
    free(sink);
}

static VkResult gpu_bench(const ReadyDirectVulkanBinding *binding, ReadyDirectVulkanReadback *probe,
                          const VkPhysicalDeviceMemoryProperties *properties, uint32_t family)
{
    const char *on = getenv("READY_GPU_BENCH");
    if (!on || (on[0] != '1' && strcmp(on, "host") != 0)) return VK_SUCCESS;
    host_bench(probe, properties);
    if (on[0] != '1') return VK_SUCCESS;
    const PFN_vkGetInstanceProcAddr resolve = binding->get_instance_proc_addr;
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)resolve(binding->instance, "vkGetDeviceProcAddr");
    PFN_vkGetPhysicalDeviceProperties get_properties =
        (PFN_vkGetPhysicalDeviceProperties)resolve(binding->instance, "vkGetPhysicalDeviceProperties");
    if (!gdpa || !get_properties) return VK_SUCCESS;
    VkPhysicalDeviceProperties device_properties;
    get_properties(binding->physical_device, &device_properties);
    const double period_ns = device_properties.limits.timestampPeriod;
    const VkDevice device = probe->device;
#define BENCH_FN(name) PFN_vk##name name = (PFN_vk##name)gdpa(device, "vk" #name)
    BENCH_FN(CreateShaderModule); BENCH_FN(DestroyShaderModule); BENCH_FN(CreateDescriptorSetLayout);
    BENCH_FN(DestroyDescriptorSetLayout); BENCH_FN(CreatePipelineLayout); BENCH_FN(DestroyPipelineLayout);
    BENCH_FN(CreateComputePipelines); BENCH_FN(DestroyPipeline); BENCH_FN(CreateDescriptorPool);
    BENCH_FN(DestroyDescriptorPool); BENCH_FN(AllocateDescriptorSets); BENCH_FN(UpdateDescriptorSets);
    BENCH_FN(CmdBindPipeline); BENCH_FN(CmdBindDescriptorSets); BENCH_FN(CmdDispatch); BENCH_FN(CmdPushConstants);
    BENCH_FN(CreateQueryPool); BENCH_FN(DestroyQueryPool); BENCH_FN(CmdWriteTimestamp); BENCH_FN(CmdResetQueryPool);
    BENCH_FN(GetQueryPoolResults); BENCH_FN(ResetCommandPool);
#undef BENCH_FN
    if (!CreateShaderModule || !CreateComputePipelines || !CmdDispatch || !CmdWriteTimestamp || !GetQueryPoolResults)
        return VK_SUCCESS;
    VkQueue queue = VK_NULL_HANDLE;
    probe->GetDeviceQueue(device, family, 0, &queue);
    VkCommandPool pool = VK_NULL_HANDLE;
    const VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                               .queueFamilyIndex = family};
    if (probe->CreateCommandPool(device, &pool_info, NULL, &pool) != VK_SUCCESS) return VK_SUCCESS;

    /* Buffers: two VRAM buffers, one system-memory (GTT) buffer. */
    const VkDeviceSize big = (VkDeviceSize)256 << 20, out_size = (VkDeviceSize)64 << 20;
    BenchBuffer vram_a = {.size = big}, vram_b = {.size = big}, gtt = {.size = big}, out = {.size = out_size};
    BenchBuffer *buffers[4] = {&vram_a, &vram_b, &gtt, &out};
    const bool device_local[4] = {true, true, false, true};
    VkResult result = VK_SUCCESS;
    for (int b = 0; b < 4 && result == VK_SUCCESS; ++b) {
        const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = buffers[b]->size,
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        result = probe->CreateBuffer(device, &info, NULL, &buffers[b]->buffer);
        VkMemoryRequirements requirements = {0};
        if (result == VK_SUCCESS) probe->GetBufferMemoryRequirements(device, buffers[b]->buffer, &requirements);
        uint32_t type = VK_MAX_MEMORY_TYPES;
        for (uint32_t t = 0; t < properties->memoryTypeCount && type == VK_MAX_MEMORY_TYPES; ++t) {
            const VkMemoryPropertyFlags flags = properties->memoryTypes[t].propertyFlags;
            if (!(requirements.memoryTypeBits & (1u << t))) continue;
            if (device_local[b] ? (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
                                : (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && !(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                type = t;
        }
        if (result == VK_SUCCESS && type == VK_MAX_MEMORY_TYPES) result = VK_ERROR_FEATURE_NOT_PRESENT;
        const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                               .allocationSize = requirements.size, .memoryTypeIndex = type};
        if (result == VK_SUCCESS) result = probe->AllocateMemory(device, &allocate, NULL, &buffers[b]->memory);
        if (result == VK_SUCCESS) result = probe->BindBufferMemory(device, buffers[b]->buffer, buffers[b]->memory, 0);
        fprintf(stderr, "READY_GPU_BENCH buffer=%d %s type=%u result=%d\n", b, device_local[b] ? "vram" : "gtt", type, result);
    }
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
    VkQueryPool queries = VK_NULL_HANDLE;
    VkPipeline pipelines[4] = {0};
    VkShaderModule modules[4] = {0};
    const VkDescriptorSetLayoutBinding bindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    const VkDescriptorSetLayoutCreateInfo set_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                      .bindingCount = 2, .pBindings = bindings};
    if (result == VK_SUCCESS) result = CreateDescriptorSetLayout(device, &set_info, NULL, &set_layout);
    const VkPushConstantRange push_range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    const VkPipelineLayoutCreateInfo layout_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push_range};
    if (result == VK_SUCCESS) result = CreatePipelineLayout(device, &layout_info, NULL, &layout);
    const uint32_t *code[4] = {ready_bench_fma_spv, ready_bench_copy_spv, ready_bench_read_spv, ready_bench_chase_spv};
    const size_t code_size[4] = {sizeof(ready_bench_fma_spv), sizeof(ready_bench_copy_spv), sizeof(ready_bench_read_spv), sizeof(ready_bench_chase_spv)};
    for (int k = 0; k < 4 && result == VK_SUCCESS; ++k) {
        const VkShaderModuleCreateInfo module_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                                      .codeSize = code_size[k], .pCode = code[k]};
        result = CreateShaderModule(device, &module_info, NULL, &modules[k]);
        const VkComputePipelineCreateInfo pipeline_info = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                      .module = modules[k], .pName = "main"}, .layout = layout};
        if (result == VK_SUCCESS) result = CreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipelines[k]);
    }
    const VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8};
    const VkDescriptorPoolCreateInfo descriptor_pool_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 4, .poolSizeCount = 1, .pPoolSizes = &pool_size};
    if (result == VK_SUCCESS) result = CreateDescriptorPool(device, &descriptor_pool_info, NULL, &descriptor_pool);
    /* Sets: 0 = fma (out, a); 1 = copy a -> b; 2 = read gtt -> out; 3 = read vram a -> out. */
    VkDescriptorSet sets[4] = {0};
    const VkDescriptorSetLayout layouts[4] = {set_layout, set_layout, set_layout, set_layout};
    const VkDescriptorSetAllocateInfo set_allocate = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptor_pool, .descriptorSetCount = 4, .pSetLayouts = layouts};
    if (result == VK_SUCCESS) result = AllocateDescriptorSets(device, &set_allocate, sets);
    const VkBuffer set_buffers[4][2] = {{out.buffer, vram_a.buffer}, {vram_b.buffer, vram_a.buffer},
                                        {out.buffer, gtt.buffer}, {out.buffer, vram_a.buffer}};
    for (int k = 0; k < 4 && result == VK_SUCCESS; ++k) {
        const VkDescriptorBufferInfo infos[2] = {{set_buffers[k][0], 0, VK_WHOLE_SIZE}, {set_buffers[k][1], 0, VK_WHOLE_SIZE}};
        const VkWriteDescriptorSet writes[2] = {
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[k], .dstBinding = 0, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[0]},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[k], .dstBinding = 1, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[1]}};
        UpdateDescriptorSets(device, 2, writes, 0, NULL);
    }
    const VkQueryPoolCreateInfo query_info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                              .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
    if (result == VK_SUCCESS) result = CreateQueryPool(device, &query_info, NULL, &queries);
    VkFence fence = VK_NULL_HANDLE;
    const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (result == VK_SUCCESS) result = probe->CreateFence(device, &fence_info, NULL, &fence);
    if (result != VK_SUCCESS) fprintf(stderr, "READY_GPU_BENCH setup failed result=%d\n", result);

    /* Pointer-chase data: a random cyclic permutation of CHASE_ENTRIES words (64 MiB,
     * well beyond the GPU's caches) written into the system-memory buffer by the CPU
     * and copied into VRAM, for the dependent-read tests below. */
    enum { CHASE_ENTRIES = 16u << 20 };
    if (result == VK_SUCCESS) {
        uint32_t *words = NULL;
        result = probe->MapMemory(device, gtt.memory, 0, (VkDeviceSize)CHASE_ENTRIES * 4, 0, (void **)&words);
        if (result == VK_SUCCESS) {
            uint32_t *chain = malloc((size_t)CHASE_ENTRIES * 4);
            if (chain) {
                for (uint32_t i = 0; i < CHASE_ENTRIES; ++i) chain[i] = i;
                uint64_t seed = 0x9e3779b97f4a7c15ull;
                for (uint32_t i = CHASE_ENTRIES - 1; i > 0; --i) {   /* Sattolo: one cycle through all entries */
                    seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
                    const uint32_t j = (uint32_t)(seed % i);
                    const uint32_t t = chain[i]; chain[i] = chain[j]; chain[j] = t;
                }
                memcpy(words, chain, (size_t)CHASE_ENTRIES * 4);
                free(chain);
            } else result = VK_ERROR_OUT_OF_HOST_MEMORY;
            probe->UnmapMemory(device, gtt.memory);
        }
        VkCommandBuffer command = VK_NULL_HANDLE;
        const VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        if (result == VK_SUCCESS) result = probe->AllocateCommandBuffers(device, &allocate, &command);
        if (result == VK_SUCCESS) result = probe->BeginCommandBuffer(command, &begin);
        if (result == VK_SUCCESS) {
            const VkBufferCopy region = {0, 0, (VkDeviceSize)CHASE_ENTRIES * 4};
            probe->CmdCopyBuffer(command, gtt.buffer, vram_a.buffer, 1, &region);
            result = probe->EndCommandBuffer(command);
        }
        const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &command};
        if (result == VK_SUCCESS) result = probe->QueueSubmit(queue, 1, &submit, fence);
        if (result == VK_SUCCESS) result = probe->WaitForFences(device, 1, &fence, VK_TRUE, 10000000000ull);
        PFN_vkResetFences reset = (PFN_vkResetFences)gdpa(device, "vkResetFences");
        if (reset) (void)reset(device, 1, &fence);
        if (result != VK_SUCCESS) fprintf(stderr, "READY_GPU_BENCH chase setup failed result=%d\n", result);
    }

    /* Each test: one dispatch between two timestamps; best of 5 runs. */
    struct { const char *name; int pipeline, set; uint32_t groups, count, iterations; double units; const char *unit; } tests[] = {
        {"fma_fp32", 0, 0, 4096, 0, 4096, 4096.0 * 256 * 4096 * 64 / 1e12, "TFLOPS"},
        /* Long enough (~0.3 s per run) for the SMU's averaged clock and power. */
        {"fma_fp32_long", 0, 0, 4096, 0, 32768, 4096.0 * 256 * 32768 * 64 / 1e12, "TFLOPS"},
        {"vram_copy", 1, 1, 8192, (uint32_t)(big / 16), 0, 2.0 * (double)big / 1e9, "GB/s"},
        {"vram_read", 2, 3, 8192, (uint32_t)(big / 16), 0, (double)big / 1e9, "GB/s"},
        {"gtt_read", 2, 2, 8192, (uint32_t)(big / 16), 0, (double)big / 1e9, "GB/s"},
        /* Dependent 4-byte reads at random addresses (descriptor- and constant-like access):
         * one workgroup gives the latency of a single read, many give the random-read rate. */
        {"vram_chase_latency", 3, 3, 1, CHASE_ENTRIES, 4096, 4096, "ns/read"},
        {"gtt_chase_latency", 3, 2, 1, CHASE_ENTRIES, 2048, 2048, "ns/read"},
        {"vram_random_reads", 3, 3, 2048, CHASE_ENTRIES, 256, 2048.0 * 64 * 256 / 1e6, "Mreads/s"},
        {"gtt_random_reads", 3, 2, 2048, CHASE_ENTRIES, 64, 2048.0 * 64 * 64 / 1e6, "Mreads/s"},
    };
    for (size_t t = 0; result == VK_SUCCESS && t < sizeof(tests) / sizeof(tests[0]); ++t) {
        double best_ms = 1e30, sum_ms = 0;
        const int runs = strstr(tests[t].name, "long") ? 12 : 5;
        for (int run = 0; run < runs && result == VK_SUCCESS; ++run) {
            (void)ResetCommandPool(device, pool, 0);
            const VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
            VkCommandBuffer command = VK_NULL_HANDLE;
            result = probe->AllocateCommandBuffers(device, &allocate, &command);
            const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            if (result == VK_SUCCESS) result = probe->BeginCommandBuffer(command, &begin);
            if (result != VK_SUCCESS) break;
            CmdResetQueryPool(command, queries, 0, 2);
            CmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[tests[t].pipeline]);
            CmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &sets[tests[t].set], 0, NULL);
            const uint32_t push[2] = {tests[t].count, tests[t].iterations};
            CmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
            CmdWriteTimestamp(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, 0);
            CmdDispatch(command, tests[t].groups, 1, 1);
            CmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
            result = probe->EndCommandBuffer(command);
            const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                                         .pCommandBuffers = &command};
            if (result == VK_SUCCESS) result = probe->QueueSubmit(queue, 1, &submit, fence);
            if (result == VK_SUCCESS) result = probe->WaitForFences(device, 1, &fence, VK_TRUE, 10000000000ull);
            uint64_t stamps[2] = {0};
            if (result == VK_SUCCESS)
                result = GetQueryPoolResults(device, queries, 0, 2, sizeof(stamps), stamps, sizeof(uint64_t),
                                             VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            const double ms = (double)(stamps[1] - stamps[0]) * period_ns / 1e6;
            if (result == VK_SUCCESS && run > 0) { if (ms < best_ms) best_ms = ms; sum_ms += ms; } /* run 0 warms up */
            PFN_vkResetFences reset = (PFN_vkResetFences)gdpa(device, "vkResetFences");
            if (reset) (void)reset(device, 1, &fence);
        }
        if (result == VK_SUCCESS)
            fprintf(stderr, "READY_GPU_BENCH test=%s best_ms=%.3f avg_ms=%.3f result=%.2f %s\n", tests[t].name, best_ms,
                    sum_ms / (runs - 1),
                    !strcmp(tests[t].unit, "ns/read") ? best_ms * 1e6 / tests[t].units : tests[t].units / (best_ms / 1e3),
                    tests[t].unit);
        else fprintf(stderr, "READY_GPU_BENCH test=%s failed result=%d\n", tests[t].name, result);
    }
    /* Fence round trip: a short dispatch, submit -> vkWaitForFences return on
     * the CPU, 200 times. notify = round trip minus the GPU's own time between
     * its timestamps (submission, IRQ, kernel fence signal and thread wake). */
    for (int variant = 0; result == VK_SUCCESS && variant < 2; ++variant) {
        enum { N = 200 };
        static double rtt[N], notify[N];
        int done = 0;
        for (int i = 0; i < N && result == VK_SUCCESS; ++i) {
            (void)ResetCommandPool(device, pool, 0);
            const VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
            VkCommandBuffer command = VK_NULL_HANDLE;
            result = probe->AllocateCommandBuffers(device, &allocate, &command);
            const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            if (result == VK_SUCCESS) result = probe->BeginCommandBuffer(command, &begin);
            if (result != VK_SUCCESS) break;
            CmdResetQueryPool(command, queries, 0, 2);
            CmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[0]);
            CmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &sets[0], 0, NULL);
            const uint32_t push[2] = {0, variant ? 256u : 1u};
            CmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
            CmdWriteTimestamp(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, 0);
            CmdDispatch(command, variant ? 4096 : 1, 1, 1);
            CmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
            result = probe->EndCommandBuffer(command);
            const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                                         .pCommandBuffers = &command};
            struct timespec a, b;
            clock_gettime(CLOCK_MONOTONIC, &a);
            if (result == VK_SUCCESS) result = probe->QueueSubmit(queue, 1, &submit, fence);
            if (result == VK_SUCCESS) result = probe->WaitForFences(device, 1, &fence, VK_TRUE, 10000000000ull);
            clock_gettime(CLOCK_MONOTONIC, &b);
            uint64_t stamps[2] = {0};
            if (result == VK_SUCCESS)
                result = GetQueryPoolResults(device, queries, 0, 2, sizeof(stamps), stamps, sizeof(uint64_t),
                                             VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            PFN_vkResetFences reset = (PFN_vkResetFences)gdpa(device, "vkResetFences");
            if (reset) (void)reset(device, 1, &fence);
            if (result != VK_SUCCESS) break;
            const double wall = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
            const double gpu = (double)(stamps[1] - stamps[0]) * period_ns / 1e6;
            rtt[done] = wall; notify[done] = wall - gpu; ++done;
            if (i % 50 == 49) usleep(3000); /* also from an idle GPU */
        }
        if (done < 10) { fprintf(stderr, "READY_GPU_BENCH fence_rtt failed result=%d\n", result); break; }
        for (int i = 1; i < done; ++i)
            for (int j = i; j > 0 && rtt[j] < rtt[j - 1]; --j) { double t = rtt[j]; rtt[j] = rtt[j - 1]; rtt[j - 1] = t; }
        for (int i = 1; i < done; ++i)
            for (int j = i; j > 0 && notify[j] < notify[j - 1]; --j) { double t = notify[j]; notify[j] = notify[j - 1]; notify[j - 1] = t; }
        fprintf(stderr, "READY_GPU_BENCH test=fence_rtt_%s n=%d rtt_ms min=%.3f med=%.3f p90=%.3f max=%.3f "
                "notify_ms min=%.3f med=%.3f p90=%.3f max=%.3f\n", variant ? "busy" : "tiny", done,
                rtt[0], rtt[done / 2], rtt[done * 9 / 10], rtt[done - 1],
                notify[0], notify[done / 2], notify[done * 9 / 10], notify[done - 1]);
    }
    /* READY_GPU_BURN_S=<seconds>: thermal load. The long FMA dispatch back to
     * back for that long keeps the GPU at full compute load with nothing else
     * in the way (no game, no presentation), so the card's own fan and thermal
     * control can be watched with the vendor sampler (READY_AMD_SAMPLE_MS,
     * READY_NVML_SAMPLE_MS). */
    const char *burn_env = getenv("READY_GPU_BURN_S");
    const double burn_seconds = burn_env ? atof(burn_env) : 0;
    if (result == VK_SUCCESS && burn_seconds > 0) {
        PFN_vkResetFences reset = (PFN_vkResetFences)gdpa(device, "vkResetFences");
        const uint64_t burn_start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        unsigned long dispatches = 0;
        fprintf(stderr, "READY_GPU_BURN start seconds=%.0f\n", burn_seconds);
        while (result == VK_SUCCESS && (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - burn_start) / 1e9 < burn_seconds) {
            (void)ResetCommandPool(device, pool, 0);
            const VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
            VkCommandBuffer command = VK_NULL_HANDLE;
            result = probe->AllocateCommandBuffers(device, &allocate, &command);
            const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            if (result == VK_SUCCESS) result = probe->BeginCommandBuffer(command, &begin);
            if (result != VK_SUCCESS) break;
            CmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[0]);
            CmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &sets[0], 0, NULL);
            const uint32_t push[2] = {0, 32768};
            CmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
            for (int k = 0; k < 4; ++k) CmdDispatch(command, 4096, 1, 1);
            result = probe->EndCommandBuffer(command);
            const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                                         .pCommandBuffers = &command};
            if (result == VK_SUCCESS) result = probe->QueueSubmit(queue, 1, &submit, fence);
            if (result == VK_SUCCESS) result = probe->WaitForFences(device, 1, &fence, VK_TRUE, 60000000000ull);
            if (reset) (void)reset(device, 1, &fence);
            ++dispatches;
        }
        fprintf(stderr, "READY_GPU_BURN done result=%d submits=%lu seconds=%.1f\n", result, dispatches,
                (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - burn_start) / 1e9);
    }
    /* Latency of one dependent 4-byte read against the footprint it is spread over
     * (READY_GPU_BENCH_FOOTPRINT=1): below the GPU's L2 (~5.5 MiB) reads hit the cache;
     * above it, a latency that keeps growing with the footprint means address-translation
     * misses (GPU page tables, and for system memory the host IOMMU too), a flat one is
     * the plain round trip of the link. */
    const char *footprint_env = getenv("READY_GPU_BENCH_FOOTPRINT");
    PFN_vkResetFences reset_fences = (PFN_vkResetFences)gdpa(device, "vkResetFences");
    for (uint32_t mib = 8; result == VK_SUCCESS && footprint_env && footprint_env[0] == '1' && mib <= 256; mib *= 2) {
        const uint32_t entries = mib << 18;   /* 4-byte words */
        uint32_t *words = NULL;
        result = probe->MapMemory(device, gtt.memory, 0, (VkDeviceSize)entries * 4, 0, (void **)&words);
        if (result != VK_SUCCESS) break;
        for (uint32_t i = 0; i < entries; ++i) words[i] = i;
        uint64_t seed = 0x2545f4914f6cdd1dull ^ mib;
        for (uint32_t i = entries - 1; i > 0; --i) {
            seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
            const uint32_t j = (uint32_t)(seed % i), t = words[i];
            words[i] = words[j]; words[j] = t;
        }
        probe->UnmapMemory(device, gtt.memory);
        double ns[2] = {0, 0};
        for (int target = -1; target < 2 && result == VK_SUCCESS; ++target) {   /* -1: copy into VRAM, 0: VRAM, 1: system memory */
            (void)ResetCommandPool(device, pool, 0);
            const VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
            VkCommandBuffer command = VK_NULL_HANDLE;
            result = probe->AllocateCommandBuffers(device, &allocate, &command);
            const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            if (result == VK_SUCCESS) result = probe->BeginCommandBuffer(command, &begin);
            if (result != VK_SUCCESS) break;
            const uint32_t iterations = target == 1 ? 1024 : 4096;
            if (target < 0) {
                const VkBufferCopy region = {0, 0, (VkDeviceSize)entries * 4};
                probe->CmdCopyBuffer(command, gtt.buffer, vram_a.buffer, 1, &region);
            } else {
                CmdResetQueryPool(command, queries, 0, 2);
                CmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[3]);
                CmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &sets[target ? 2 : 3], 0, NULL);
                const uint32_t push[2] = {entries, iterations};
                CmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
                CmdWriteTimestamp(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, 0);
                CmdDispatch(command, 1, 1, 1);
                CmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
            }
            result = probe->EndCommandBuffer(command);
            const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &command};
            if (result == VK_SUCCESS) result = probe->QueueSubmit(queue, 1, &submit, fence);
            if (result == VK_SUCCESS) result = probe->WaitForFences(device, 1, &fence, VK_TRUE, 10000000000ull);
            if (reset_fences) (void)reset_fences(device, 1, &fence);
            uint64_t stamps[2] = {0};
            if (result == VK_SUCCESS && target >= 0) {
                result = GetQueryPoolResults(device, queries, 0, 2, sizeof(stamps), stamps, sizeof(uint64_t),
                                             VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
                ns[target] = (double)(stamps[1] - stamps[0]) * period_ns / iterations;
            }
        }
        if (result == VK_SUCCESS)
            fprintf(stderr, "READY_GPU_BENCH footprint_mib=%u vram_ns_per_read=%.0f sysmem_ns_per_read=%.0f ratio=%.1f\n", mib,
                    ns[0], ns[1], ns[0] > 0 ? ns[1] / ns[0] : 0);
        else fprintf(stderr, "READY_GPU_BENCH footprint_mib=%u failed result=%d\n", mib, result);
    }
    if (fence) probe->DestroyFence(device, fence, NULL);
    if (queries) DestroyQueryPool(device, queries, NULL);
    if (descriptor_pool) DestroyDescriptorPool(device, descriptor_pool, NULL);
    for (int k = 0; k < 4; ++k) {
        if (pipelines[k]) DestroyPipeline(device, pipelines[k], NULL);
        if (modules[k]) DestroyShaderModule(device, modules[k], NULL);
    }
    if (layout) DestroyPipelineLayout(device, layout, NULL);
    if (set_layout) DestroyDescriptorSetLayout(device, set_layout, NULL);
    for (int b = 0; b < 4; ++b) {
        if (buffers[b]->buffer) probe->DestroyBuffer(device, buffers[b]->buffer, NULL);
        if (buffers[b]->memory) probe->FreeMemory(device, buffers[b]->memory, NULL);
    }
    probe->DestroyCommandPool(device, pool, NULL);
    return VK_SUCCESS;
}

/* READY_GPU_QUEUE_STRESS=<seconds>: diagnostic. Several threads, each with a
 * queue of its own, submit small compute and transfer work at the same time
 * and check what comes back. Queues of one family are independent objects
 * for an application; this shows whether the driver stack under this process
 * keeps them independent too (a device loss or a wrong word is a failure).
 * READY_GPU_QUEUE_STRESS_QUEUES=G,C: queues in the graphics family and in the
 * compute-only family (default 2,3). READY_GPU_QUEUE_STRESS_SERIAL=1: one lock
 * around every submit. READY_GPU_QUEUE_STRESS_TS=1: timestamp queries too. */
#include <pthread.h>
#include <stdatomic.h>
#define STRESS_COMMANDS(X) \
    X(GetDeviceQueue) X(CreateBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(BindBufferMemory) X(MapMemory) \
    X(InvalidateMappedMemoryRanges) X(CreateCommandPool) X(AllocateCommandBuffers) X(ResetCommandBuffer) \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdFillBuffer) X(CmdPipelineBarrier) X(CmdCopyBuffer) \
    X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdDispatch) X(CreateFence) X(ResetFences) \
    X(WaitForFences) X(QueueSubmit) X(CreateShaderModule) X(CreateDescriptorSetLayout) X(CreatePipelineLayout) \
    X(CreateComputePipelines) X(CreateDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
    X(CreateQueryPool) X(CmdResetQueryPool) X(CmdWriteTimestamp) X(DeviceWaitIdle) X(DestroyDevice)
typedef struct {
#define DECLARE(name) PFN_vk##name name;
    STRESS_COMMANDS(DECLARE)
#undef DECLARE
    VkDevice device;
    const VkPhysicalDeviceMemoryProperties *memory;
    VkPipeline pipeline;
    VkPipelineLayout layout;
    VkDescriptorSetLayout set_layout;
    pthread_mutex_t serial_lock;
    bool serial, timestamps;
    VkQueryPool shared_queries;   /* READY_GPU_QUEUE_STRESS_TS=2: one pool, two queries per worker */
    double deadline;
    atomic_int stop;
} StressShared;
typedef struct {
    StressShared *shared;
    pthread_t thread;
    unsigned index;
    uint32_t family, queue_index;
    VkQueue queue;
    unsigned long submits, mismatches;
    VkResult result;
    const char *step;
} StressWorker;

static double stress_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static VkResult stress_buffer(StressShared *g, VkDeviceSize size, VkBufferUsageFlags usage, bool host, VkBuffer *buffer,
                              VkDeviceMemory *memory)
{
    const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage,
                                     .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkResult result = g->CreateBuffer(g->device, &info, NULL, buffer);
    if (result != VK_SUCCESS) return result;
    VkMemoryRequirements requirements = {0};
    g->GetBufferMemoryRequirements(g->device, *buffer, &requirements);
    uint32_t type = VK_MAX_MEMORY_TYPES;
    for (uint32_t t = 0; t < g->memory->memoryTypeCount && type == VK_MAX_MEMORY_TYPES; ++t) {
        const VkMemoryPropertyFlags flags = g->memory->memoryTypes[t].propertyFlags;
        if (!(requirements.memoryTypeBits & (1u << t))) continue;
        if (host ? (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0
                 : (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
            type = t;
    }
    if (type == VK_MAX_MEMORY_TYPES) return VK_ERROR_FEATURE_NOT_PRESENT;
    const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                           .allocationSize = requirements.size, .memoryTypeIndex = type};
    result = g->AllocateMemory(g->device, &allocate, NULL, memory);
    if (result == VK_SUCCESS) result = g->BindBufferMemory(g->device, *buffer, *memory, 0);
    return result;
}

static void *stress_worker(void *context)
{
    StressWorker *w = context;
    StressShared *g = w->shared;
    enum { WORDS = 1024 };
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer out = VK_NULL_HANDLE, in = VK_NULL_HANDLE, source = VK_NULL_HANDLE, target = VK_NULL_HANDLE;
    VkDeviceMemory out_memory = VK_NULL_HANDLE, in_memory = VK_NULL_HANDLE, source_memory = VK_NULL_HANDLE,
                   target_memory = VK_NULL_HANDLE;
    VkDescriptorPool descriptors = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkQueryPool queries = VK_NULL_HANDLE;
    uint32_t *mapped = NULL;
    VkResult result;
#define STEP(name, call) do { w->step = name; result = (call); if (result != VK_SUCCESS) goto done; } while (0)
    const VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = w->family, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    STEP("pool", g->CreateCommandPool(g->device, &pool_info, NULL, &pool));
    const VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    STEP("command", g->AllocateCommandBuffers(g->device, &allocate, &command));
    const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    STEP("fence", g->CreateFence(g->device, &fence_info, NULL, &fence));
    STEP("out", stress_buffer(g, 4u << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, &out, &out_memory));
    STEP("in", stress_buffer(g, 4u << 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, &in, &in_memory));
    STEP("source", stress_buffer(g, WORDS * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false,
                                 &source, &source_memory));
    STEP("target", stress_buffer(g, WORDS * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, &target, &target_memory));
    STEP("map", g->MapMemory(g->device, target_memory, 0, VK_WHOLE_SIZE, 0, (void **)&mapped));
    const VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2};
    const VkDescriptorPoolCreateInfo descriptor_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size};
    STEP("descriptor_pool", g->CreateDescriptorPool(g->device, &descriptor_info, NULL, &descriptors));
    const VkDescriptorSetAllocateInfo set_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptors, .descriptorSetCount = 1, .pSetLayouts = &g->set_layout};
    STEP("set", g->AllocateDescriptorSets(g->device, &set_info, &set));
    const VkDescriptorBufferInfo infos[2] = {{out, 0, VK_WHOLE_SIZE}, {in, 0, VK_WHOLE_SIZE}};
    const VkWriteDescriptorSet writes[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[1]}};
    g->UpdateDescriptorSets(g->device, 2, writes, 0, NULL);
    uint32_t first_query = 0;
    if (g->shared_queries) {
        queries = g->shared_queries;
        first_query = 2 * w->index;
    } else if (g->timestamps) {
        const VkQueryPoolCreateInfo query_info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                                  .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
        STEP("queries", g->CreateQueryPool(g->device, &query_info, NULL, &queries));
    }
    while (!atomic_load(&g->stop) && stress_now() < g->deadline) {
        const uint32_t seed = ((w->index + 1) << 24) | (uint32_t)(w->submits & 0xffffff);
        const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        STEP("reset", g->ResetCommandBuffer(command, 0));
        STEP("begin", g->BeginCommandBuffer(command, &begin));
        if (queries) {
            g->CmdResetQueryPool(command, queries, first_query, 2);
            g->CmdWriteTimestamp(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries, first_query);
        }
        g->CmdFillBuffer(command, source, 0, VK_WHOLE_SIZE, seed);
        g->CmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, g->pipeline);
        g->CmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, g->layout, 0, 1, &set, 0, NULL);
        /* Dispatch sizes vary so that command streams differ in length. */
        const uint32_t dispatches = 1 + (uint32_t)(w->submits % 5);
        for (uint32_t k = 0; k < dispatches; ++k) {
            const uint32_t push[2] = {0, 4 + (uint32_t)((w->submits + k) % 13)};
            g->CmdPushConstants(command, g->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
            g->CmdDispatch(command, 1 + (uint32_t)((w->submits * 7 + k) % 48), 1, 1);
        }
        const VkBufferMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = source, .size = VK_WHOLE_SIZE};
        g->CmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1,
                              &barrier, 0, NULL);
        const VkBufferCopy region = {0, 0, WORDS * 4};
        g->CmdCopyBuffer(command, source, target, 1, &region);
        if (queries) g->CmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, first_query + 1);
        STEP("end", g->EndCommandBuffer(command));
        const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                                     .pCommandBuffers = &command};
        STEP("reset_fence", g->ResetFences(g->device, 1, &fence));
        if (g->serial) pthread_mutex_lock(&g->serial_lock);
        w->step = "submit";
        result = g->QueueSubmit(w->queue, 1, &submit, fence);
        if (g->serial) pthread_mutex_unlock(&g->serial_lock);
        if (result != VK_SUCCESS) goto done;
        STEP("wait", g->WaitForFences(g->device, 1, &fence, VK_TRUE, 10000000000ull));
        const VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = target_memory,
                                           .size = VK_WHOLE_SIZE};
        (void)g->InvalidateMappedMemoryRanges(g->device, 1, &range);
        for (unsigned i = 0; i < WORDS; ++i)
            if (mapped[i] != seed) {
                if (w->mismatches++ < 3)
                    fprintf(stderr, "READY_GPU_QUEUE_STRESS worker=%u submit=%lu word=%u got=%08x expected=%08x\n", w->index,
                            w->submits, i, mapped[i], seed);
                break;
            }
        ++w->submits;
    }
    w->step = "finished";
    result = VK_SUCCESS;
done:
#undef STEP
    w->result = result;
    if (result != VK_SUCCESS) atomic_store(&g->stop, 1);
    return NULL;
}

static void queue_stress(const ReadyDirectVulkanBinding *binding, const VkPhysicalDeviceMemoryProperties *memory)
{
    const char *seconds_env = getenv("READY_GPU_QUEUE_STRESS");
    const double seconds = seconds_env ? atof(seconds_env) : 0;
    if (seconds <= 0) return;
    const PFN_vkGetInstanceProcAddr resolve = binding->get_instance_proc_addr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queues = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)
        resolve(binding->instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkCreateDevice create = (PFN_vkCreateDevice)resolve(binding->instance, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)resolve(binding->instance, "vkGetDeviceProcAddr");
    if (!get_queues || !create || !gdpa) return;
    VkQueueFamilyProperties families[16];
    uint32_t family_count = 16;
    get_queues(binding->physical_device, &family_count, families);
    uint32_t graphics = UINT32_MAX, compute = UINT32_MAX;
    for (uint32_t f = 0; f < family_count; ++f) {
        const VkQueueFlags q = families[f].queueFlags;
        if (graphics == UINT32_MAX && (q & VK_QUEUE_GRAPHICS_BIT) && (q & VK_QUEUE_COMPUTE_BIT)) graphics = f;
        if (compute == UINT32_MAX && (q & VK_QUEUE_COMPUTE_BIT) && !(q & VK_QUEUE_GRAPHICS_BIT)) compute = f;
        fprintf(stderr, "READY_GPU_QUEUE_STRESS family=%u flags=%#x queues=%u\n", f, q, families[f].queueCount);
    }
    unsigned wanted[2] = {2, 3};
    const char *layout_env = getenv("READY_GPU_QUEUE_STRESS_QUEUES");
    if (layout_env) (void)sscanf(layout_env, "%u,%u", &wanted[0], &wanted[1]);
    const uint32_t family_of[2] = {graphics, compute};
    static const float priorities[16] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    VkDeviceQueueCreateInfo queue_infos[2];
    uint32_t info_count = 0;
    unsigned counts[2] = {0, 0};
    for (int k = 0; k < 2; ++k) {
        if (family_of[k] == UINT32_MAX) continue;
        counts[k] = wanted[k] < families[family_of[k]].queueCount ? wanted[k] : families[family_of[k]].queueCount;
        if (counts[k] > 16) counts[k] = 16;
        if (!counts[k]) continue;
        queue_infos[info_count++] = (VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = family_of[k], .queueCount = counts[k], .pQueuePriorities = priorities};
    }
    static StressShared g;
    memset(&g, 0, sizeof(g));
    const VkDeviceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = info_count,
                                     .pQueueCreateInfos = queue_infos};
    VkResult result = info_count ? create(binding->physical_device, &info, NULL, &g.device) : VK_ERROR_FEATURE_NOT_PRESENT;
    fprintf(stderr, "READY_GPU_QUEUE_STRESS device result=%d graphics_family=%d queues=%u compute_family=%d queues=%u\n",
            result, (int)graphics, counts[0], (int)compute, counts[1]);
    if (result != VK_SUCCESS) return;
#define LOAD(name) g.name = (PFN_vk##name)gdpa(g.device, "vk" #name); if (!g.name) { fprintf(stderr, "READY_GPU_QUEUE_STRESS missing vk" #name "\n"); return; }
    STRESS_COMMANDS(LOAD)
#undef LOAD
    g.memory = memory;
    pthread_mutex_init(&g.serial_lock, NULL);
    const char *serial = getenv("READY_GPU_QUEUE_STRESS_SERIAL"), *stamps = getenv("READY_GPU_QUEUE_STRESS_TS");
    g.serial = serial && serial[0] == '1';
    g.timestamps = stamps && (stamps[0] == '1' || stamps[0] == '2');
    if (stamps && stamps[0] == '2') {
        const VkQueryPoolCreateInfo query_info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                                  .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 64};
        if (g.CreateQueryPool(g.device, &query_info, NULL, &g.shared_queries) != VK_SUCCESS) g.shared_queries = VK_NULL_HANDLE;
    }
    const VkDescriptorSetLayoutBinding bindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    const VkDescriptorSetLayoutCreateInfo set_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                      .bindingCount = 2, .pBindings = bindings};
    result = g.CreateDescriptorSetLayout(g.device, &set_info, NULL, &g.set_layout);
    const VkPushConstantRange push_range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    const VkPipelineLayoutCreateInfo layout_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &g.set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push_range};
    if (result == VK_SUCCESS) result = g.CreatePipelineLayout(g.device, &layout_info, NULL, &g.layout);
    VkShaderModule module = VK_NULL_HANDLE;
    const VkShaderModuleCreateInfo module_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(ready_bench_fma_spv), .pCode = ready_bench_fma_spv};
    if (result == VK_SUCCESS) result = g.CreateShaderModule(g.device, &module_info, NULL, &module);
    const VkComputePipelineCreateInfo pipeline_info = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = module, .pName = "main"}, .layout = g.layout};
    if (result == VK_SUCCESS) result = g.CreateComputePipelines(g.device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &g.pipeline);
    if (result != VK_SUCCESS) { fprintf(stderr, "READY_GPU_QUEUE_STRESS setup failed result=%d\n", result); return; }
    static StressWorker workers[32];
    memset(workers, 0, sizeof(workers));
    unsigned worker_count = 0;
    for (int k = 0; k < 2; ++k)
        for (unsigned q = 0; q < counts[k]; ++q) {
            StressWorker *w = &workers[worker_count];
            w->shared = &g; w->index = worker_count++; w->family = family_of[k]; w->queue_index = q; w->step = "start";
            g.GetDeviceQueue(g.device, w->family, q, &w->queue);
        }
    const double start = stress_now();
    g.deadline = start + seconds;
    fprintf(stderr, "READY_GPU_QUEUE_STRESS start seconds=%.0f workers=%u serial=%d timestamps=%d shared_pool=%d\n", seconds,
            worker_count, g.serial, g.timestamps, g.shared_queries != VK_NULL_HANDLE);
    for (unsigned i = 0; i < worker_count; ++i) (void)pthread_create(&workers[i].thread, NULL, stress_worker, &workers[i]);
    unsigned long total = 0, mismatches = 0;
    int failed = 0;
    for (unsigned i = 0; i < worker_count; ++i) {
        (void)pthread_join(workers[i].thread, NULL);
        fprintf(stderr, "READY_GPU_QUEUE_STRESS worker=%u family=%u queue=%u submits=%lu mismatches=%lu result=%d step=%s\n", i,
                workers[i].family, workers[i].queue_index, workers[i].submits, workers[i].mismatches, workers[i].result,
                workers[i].step);
        total += workers[i].submits; mismatches += workers[i].mismatches; failed |= workers[i].result != VK_SUCCESS;
    }
    fprintf(stderr, "READY_GPU_QUEUE_STRESS done %s submits=%lu mismatches=%lu seconds=%.1f\n",
            failed || mismatches ? "FAILED" : "PASSED", total, mismatches, stress_now() - start);
    if (!failed) (void)g.DeviceWaitIdle(g.device);
    g.DestroyDevice(g.device, NULL);
}


/* READY_GPU_HANDOFF_TEST=<frames>: diagnostic. What a presentation layer does
 * with an application's frame: the image is written on a graphics queue
 * (render-pass clear, or vkCmdClearColorImage with READY_GPU_HANDOFF_CLEAR=image)
 * and left in PRESENT_SRC; another queue moves it to SHADER_READ_ONLY, samples
 * it in a compute shader and moves it back. READY_GPU_HANDOFF_QUEUE=compute
 * (default: a queue of the compute-only family) or graphics (a second queue
 * of the graphics family). Every frame the sampled words are checked. */
#include "ReadyGpuHandoffShader.h"
#define HANDOFF_COMMANDS(X) \
    X(GetDeviceQueue) X(CreateBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(BindBufferMemory) X(MapMemory) \
    X(InvalidateMappedMemoryRanges) X(CreateCommandPool) X(AllocateCommandBuffers) X(ResetCommandBuffer) \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdPipelineBarrier) X(CmdCopyBuffer) X(CmdBindPipeline) \
    X(CmdBindDescriptorSets) X(CmdDispatch) X(CreateFence) X(ResetFences) X(WaitForFences) X(QueueSubmit) \
    X(CreateShaderModule) X(CreateDescriptorSetLayout) X(CreatePipelineLayout) X(CreateComputePipelines) \
    X(CreateDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(DeviceWaitIdle) X(DestroyDevice) \
    X(CreateImage) X(GetImageMemoryRequirements) X(BindImageMemory) X(CreateImageView) X(CreateSampler) \
    X(CreateRenderPass) X(CreateFramebuffer) X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdClearColorImage)
static void handoff_test(const ReadyDirectVulkanBinding *binding, const VkPhysicalDeviceMemoryProperties *memory)
{
    const char *frames_env = getenv("READY_GPU_HANDOFF_TEST");
    const unsigned long frames = frames_env ? strtoul(frames_env, NULL, 10) : 0;
    if (!frames) return;
    const char *queue_env = getenv("READY_GPU_HANDOFF_QUEUE"), *clear_env = getenv("READY_GPU_HANDOFF_CLEAR");
    const bool consumer_graphics = queue_env && !strcmp(queue_env, "graphics");
    const bool clear_image = clear_env && !strcmp(clear_env, "image");
    const PFN_vkGetInstanceProcAddr resolve = binding->get_instance_proc_addr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queues = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)
        resolve(binding->instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkCreateDevice create = (PFN_vkCreateDevice)resolve(binding->instance, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)resolve(binding->instance, "vkGetDeviceProcAddr");
    if (!get_queues || !create || !gdpa) return;
    VkQueueFamilyProperties families[16];
    uint32_t family_count = 16;
    get_queues(binding->physical_device, &family_count, families);
    uint32_t graphics = UINT32_MAX, compute = UINT32_MAX;
    for (uint32_t f = 0; f < family_count; ++f) {
        const VkQueueFlags q = families[f].queueFlags;
        if (graphics == UINT32_MAX && (q & VK_QUEUE_GRAPHICS_BIT) && (q & VK_QUEUE_COMPUTE_BIT)) graphics = f;
        if (compute == UINT32_MAX && (q & VK_QUEUE_COMPUTE_BIT) && !(q & VK_QUEUE_GRAPHICS_BIT)) compute = f;
    }
    if (graphics == UINT32_MAX) return;
    if (compute == UINT32_MAX || consumer_graphics) compute = graphics;
    const bool same_family = compute == graphics;
    if (same_family && families[graphics].queueCount < 2) return;
    static const float priorities[2] = {1, 1};
    const VkDeviceQueueCreateInfo queue_infos[2] = {
        {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = graphics,
         .queueCount = same_family ? 2 : 1, .pQueuePriorities = priorities},
        {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = compute, .queueCount = 1,
         .pQueuePriorities = priorities}};
    const VkDeviceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                     .queueCreateInfoCount = same_family ? 1 : 2, .pQueueCreateInfos = queue_infos};
    struct {
#define DECLARE(name) PFN_vk##name name;
        HANDOFF_COMMANDS(DECLARE)
#undef DECLARE
    } v;
    VkDevice device = VK_NULL_HANDLE;
    VkResult result = create(binding->physical_device, &info, NULL, &device);
    fprintf(stderr, "READY_GPU_HANDOFF device result=%d writer=%u:0 reader=%u:%u clear=%s frames=%lu\n", result, graphics, compute,
            same_family ? 1 : 0, clear_image ? "image" : "renderpass", frames);
    if (result != VK_SUCCESS) return;
#define LOAD(name) v.name = (PFN_vk##name)gdpa(device, "vk" #name); if (!v.name) { fprintf(stderr, "READY_GPU_HANDOFF missing vk" #name "\n"); return; }
    HANDOFF_COMMANDS(LOAD)
#undef LOAD
    enum { WIDTH = 1920, HEIGHT = 1080, WORDS = 64 * 64 };
    const char *step = "setup";
    unsigned long frame = 0, mismatches = 0;
    VkQueue writer = VK_NULL_HANDLE, reader = VK_NULL_HANDLE;
    v.GetDeviceQueue(device, graphics, 0, &writer);
    v.GetDeviceQueue(device, compute, same_family ? 1 : 0, &reader);
#define STEP(name, call) do { step = name; result = (call); if (result != VK_SUCCESS) goto done; } while (0)
    VkImage image = VK_NULL_HANDLE;
    const uint32_t sharing[2] = {graphics, compute};
    const VkImageCreateInfo image_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {WIDTH, HEIGHT, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = same_family ? VK_SHARING_MODE_EXCLUSIVE : VK_SHARING_MODE_CONCURRENT,
        .queueFamilyIndexCount = same_family ? 0 : 2, .pQueueFamilyIndices = same_family ? NULL : sharing,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    STEP("image", v.CreateImage(device, &image_info, NULL, &image));
    VkMemoryRequirements requirements = {0};
    v.GetImageMemoryRequirements(device, image, &requirements);
    uint32_t type = VK_MAX_MEMORY_TYPES;
    for (uint32_t t = 0; t < memory->memoryTypeCount && type == VK_MAX_MEMORY_TYPES; ++t)
        if ((requirements.memoryTypeBits & (1u << t)) && (memory->memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            type = t;
    VkDeviceMemory image_memory = VK_NULL_HANDLE;
    const VkMemoryAllocateInfo image_allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                                 .allocationSize = requirements.size, .memoryTypeIndex = type};
    STEP("image_memory", type == VK_MAX_MEMORY_TYPES ? VK_ERROR_FEATURE_NOT_PRESENT
                                                       : v.AllocateMemory(device, &image_allocate, NULL, &image_memory));
    STEP("image_bind", v.BindImageMemory(device, image, image_memory, 0));
    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    const VkImageViewCreateInfo view_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM, .subresourceRange = range};
    STEP("view", v.CreateImageView(device, &view_info, NULL, &view));
    VkSampler sampler = VK_NULL_HANDLE;
    const VkSamplerCreateInfo sampler_info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    STEP("sampler", v.CreateSampler(device, &sampler_info, NULL, &sampler));
    VkRenderPass pass = VK_NULL_HANDLE;
    const VkAttachmentDescription attachment = {.format = VK_FORMAT_B8G8R8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR};
    const VkAttachmentReference reference = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
                                          .pColorAttachments = &reference};
    const VkRenderPassCreateInfo pass_info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
        .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass};
    STEP("render_pass", v.CreateRenderPass(device, &pass_info, NULL, &pass));
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    const VkFramebufferCreateInfo framebuffer_info = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = pass,
        .attachmentCount = 1, .pAttachments = &view, .width = WIDTH, .height = HEIGHT, .layers = 1};
    STEP("framebuffer", v.CreateFramebuffer(device, &framebuffer_info, NULL, &framebuffer));
    /* Result buffers: storage in VRAM, a host-visible copy. */
    VkBuffer words = VK_NULL_HANDLE, host = VK_NULL_HANDLE;
    VkDeviceMemory words_memory = VK_NULL_HANDLE, host_memory = VK_NULL_HANDLE;
    for (int b = 0; b < 2; ++b) {
        const VkBufferCreateInfo buffer_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = WORDS * 4,
            .usage = b ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        VkBuffer *buffer = b ? &host : &words;
        VkDeviceMemory *buffer_memory = b ? &host_memory : &words_memory;
        STEP("buffer", v.CreateBuffer(device, &buffer_info, NULL, buffer));
        v.GetBufferMemoryRequirements(device, *buffer, &requirements);
        type = VK_MAX_MEMORY_TYPES;
        for (uint32_t t = 0; t < memory->memoryTypeCount && type == VK_MAX_MEMORY_TYPES; ++t) {
            const VkMemoryPropertyFlags flags = memory->memoryTypes[t].propertyFlags;
            if (!(requirements.memoryTypeBits & (1u << t))) continue;
            if (b ? (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0
                  : (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) type = t;
        }
        const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                               .allocationSize = requirements.size, .memoryTypeIndex = type};
        STEP("buffer_memory", type == VK_MAX_MEMORY_TYPES ? VK_ERROR_FEATURE_NOT_PRESENT
                                                            : v.AllocateMemory(device, &allocate, NULL, buffer_memory));
        STEP("buffer_bind", v.BindBufferMemory(device, *buffer, *buffer_memory, 0));
    }
    uint32_t *mapped = NULL;
    STEP("map", v.MapMemory(device, host_memory, 0, VK_WHOLE_SIZE, 0, (void **)&mapped));
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    const VkDescriptorSetLayoutBinding bindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    const VkDescriptorSetLayoutCreateInfo set_layout_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                             .bindingCount = 2, .pBindings = bindings};
    STEP("set_layout", v.CreateDescriptorSetLayout(device, &set_layout_info, NULL, &set_layout));
    VkPipelineLayout layout = VK_NULL_HANDLE;
    const VkPipelineLayoutCreateInfo layout_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                    .setLayoutCount = 1, .pSetLayouts = &set_layout};
    STEP("layout", v.CreatePipelineLayout(device, &layout_info, NULL, &layout));
    VkShaderModule module = VK_NULL_HANDLE;
    const VkShaderModuleCreateInfo module_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(ready_handoff_spv), .pCode = ready_handoff_spv};
    STEP("module", v.CreateShaderModule(device, &module_info, NULL, &module));
    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkComputePipelineCreateInfo pipeline_info = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = module, .pName = "main"}, .layout = layout};
    STEP("pipeline", v.CreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline));
    VkDescriptorPool descriptors = VK_NULL_HANDLE;
    const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    const VkDescriptorPoolCreateInfo descriptor_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
                                                        .poolSizeCount = 2, .pPoolSizes = sizes};
    STEP("descriptor_pool", v.CreateDescriptorPool(device, &descriptor_info, NULL, &descriptors));
    VkDescriptorSet set = VK_NULL_HANDLE;
    const VkDescriptorSetAllocateInfo set_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptors, .descriptorSetCount = 1, .pSetLayouts = &set_layout};
    STEP("set", v.AllocateDescriptorSets(device, &set_info, &set));
    const VkDescriptorImageInfo image_binding = {sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorBufferInfo buffer_binding = {words, 0, VK_WHOLE_SIZE};
    const VkWriteDescriptorSet writes[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &image_binding},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffer_binding}};
    v.UpdateDescriptorSets(device, 2, writes, 0, NULL);
    VkCommandPool pools[2] = {0};
    VkCommandBuffer commands[2] = {0};
    for (int k = 0; k < 2; ++k) {
        const VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .queueFamilyIndex = k ? compute : graphics, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
        STEP("pool", v.CreateCommandPool(device, &pool_info, NULL, &pools[k]));
        const VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = pools[k], .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        STEP("command", v.AllocateCommandBuffers(device, &allocate, &commands[k]));
    }
    VkFence fence = VK_NULL_HANDLE;
    const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    STEP("fence", v.CreateFence(device, &fence_info, NULL, &fence));
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    for (frame = 0; frame < frames; ++frame) {
        /* Clear colours: black and white (what a fade or a loading screen shows) and arbitrary ones. */
        static const uint8_t table[6][4] = {{0, 0, 0, 0}, {0, 0, 0, 255}, {255, 255, 255, 255}, {0, 0, 0, 0},
                                            {17, 99, 201, 255}, {255, 0, 0, 128}};
        uint8_t rgba[4];
        memcpy(rgba, table[frame % 6], 4);
        if (frame % 6 == 4) { rgba[0] = (uint8_t)(frame * 7); rgba[1] = (uint8_t)(frame * 13); rgba[2] = (uint8_t)(frame * 29); }
        const VkClearValue clear = {.color = {.float32 = {rgba[0] / 255.0f, rgba[1] / 255.0f, rgba[2] / 255.0f, rgba[3] / 255.0f}}};
        const uint32_t expected = (uint32_t)rgba[0] | (uint32_t)rgba[1] << 8 | (uint32_t)rgba[2] << 16 | (uint32_t)rgba[3] << 24;
        STEP("writer_begin", v.BeginCommandBuffer(commands[0], &begin));
        if (clear_image) {
            VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image, .subresourceRange = range};
            v.CmdPipelineBarrier(commands[0], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
                                 NULL, 1, &barrier);
            v.CmdClearColorImage(commands[0], image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear.color, 1, &range);
            barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; barrier.dstAccessMask = 0;
            barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            v.CmdPipelineBarrier(commands[0], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL,
                                 0, NULL, 1, &barrier);
        } else {
            const VkRenderPassBeginInfo pass_begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = pass,
                .framebuffer = framebuffer, .renderArea = {{0, 0}, {WIDTH, HEIGHT}}, .clearValueCount = 1, .pClearValues = &clear};
            v.CmdBeginRenderPass(commands[0], &pass_begin, VK_SUBPASS_CONTENTS_INLINE);
            v.CmdEndRenderPass(commands[0]);
        }
        STEP("writer_end", v.EndCommandBuffer(commands[0]));
        VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands[0]};
        STEP("writer_reset_fence", v.ResetFences(device, 1, &fence));
        STEP("writer_submit", v.QueueSubmit(writer, 1, &submit, fence));
        STEP("writer_wait", v.WaitForFences(device, 1, &fence, VK_TRUE, 10000000000ull));
        /* The reader does exactly what the presentation layer's encode does. */
        STEP("reader_begin", v.BeginCommandBuffer(commands[1], &begin));
        VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
            .subresourceRange = range};
        v.CmdPipelineBarrier(commands[1], VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL,
                             0, NULL, 1, &barrier);
        v.CmdBindPipeline(commands[1], VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        v.CmdBindDescriptorSets(commands[1], VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
        v.CmdDispatch(commands[1], 8, 8, 1);
        barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT; barrier.dstAccessMask = 0;
        barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        v.CmdPipelineBarrier(commands[1], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL,
                             0, NULL, 1, &barrier);
        const VkBufferMemoryBarrier buffer_barrier = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .buffer = words,
            .size = VK_WHOLE_SIZE};
        v.CmdPipelineBarrier(commands[1], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1,
                             &buffer_barrier, 0, NULL);
        const VkBufferCopy region = {0, 0, WORDS * 4};
        v.CmdCopyBuffer(commands[1], words, host, 1, &region);
        STEP("reader_end", v.EndCommandBuffer(commands[1]));
        submit.pCommandBuffers = &commands[1];
        STEP("reader_reset_fence", v.ResetFences(device, 1, &fence));
        STEP("reader_submit", v.QueueSubmit(reader, 1, &submit, fence));
        STEP("reader_wait", v.WaitForFences(device, 1, &fence, VK_TRUE, 10000000000ull));
        const VkMappedMemoryRange mapped_range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = host_memory,
                                                  .size = VK_WHOLE_SIZE};
        (void)v.InvalidateMappedMemoryRanges(device, 1, &mapped_range);
        for (unsigned i = 0; i < WORDS; ++i)
            if (mapped[i] != expected) {
                if (mismatches++ < 6)
                    fprintf(stderr, "READY_GPU_HANDOFF frame=%lu word=%u got=%08x expected=%08x\n", frame, i, mapped[i], expected);
                break;
            }
    }
    step = "finished";
done:
#undef STEP
    fprintf(stderr, "READY_GPU_HANDOFF done %s frames=%lu/%lu mismatches=%lu result=%d step=%s\n",
            result == VK_SUCCESS && !mismatches ? "PASSED" : "FAILED", frame, frames, mismatches, result, step);
    if (result == VK_SUCCESS) (void)v.DeviceWaitIdle(device);
    v.DestroyDevice(device, NULL);
}


VkResult ready_direct_vulkan_readback_start(const ReadyDirectVulkanBinding *binding,
                                            ReadyDirectVulkanReadback **readback)
{
    if (binding == NULL || binding->instance == VK_NULL_HANDLE || binding->physical_device == VK_NULL_HANDLE ||
        binding->get_instance_proc_addr == NULL || readback == NULL || *readback != NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const PFN_vkGetInstanceProcAddr resolve = binding->get_instance_proc_addr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_queues = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)
        resolve(binding->instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkGetPhysicalDeviceMemoryProperties get_memory = (PFN_vkGetPhysicalDeviceMemoryProperties)
        resolve(binding->instance, "vkGetPhysicalDeviceMemoryProperties");
    if (get_queues == NULL || get_memory == NULL) {
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    uint32_t family;
    VkResult result = transfer_queue_family(binding->physical_device, get_queues, &family);
    if (result != VK_SUCCESS) {
        return result;
    }
    ReadyDirectVulkanReadback *probe = calloc(1, sizeof(*probe));
    if (probe == NULL) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    result = create_probe_device(binding, family, probe);
    if (result == VK_SUCCESS) {
        VkPhysicalDeviceMemoryProperties memory = {0};
        get_memory(binding->physical_device, &memory);
        result = create_buffer(probe, &memory, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &probe->source);
        if (result == VK_SUCCESS) {
            result = create_buffer(probe, &memory, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &probe->target);
        }
        if (result == VK_SUCCESS) {
            result = eviction_stress(probe, &memory);
        }
        if (result == VK_SUCCESS) {
            result = gpu_bench(binding, probe, &memory, family);
        }
        if (result == VK_SUCCESS) {
            queue_stress(binding, &memory);
            handoff_test(binding, &memory);
        }
        if (result == VK_SUCCESS) {
            result = submit_readback(probe, family);
        }
    }
    if (result == VK_SUCCESS) {
        *readback = probe;
    } else {
        destroy_readback(probe);
    }
    return result;
}

static VkResult verify_readback(const ReadyDirectVulkanReadback *probe, ReadyDirectVulkanReadbackReport *report)
{
    void *mapped = NULL;
    VkResult result = probe->MapMemory(probe->device, probe->target.memory, 0, VK_WHOLE_SIZE, 0, &mapped);
    if (result != VK_SUCCESS) {
        return result;
    }
    if (!probe->target.coherent) {
        const VkMappedMemoryRange range = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .memory = probe->target.memory,
            .size = VK_WHOLE_SIZE,
        };
        result = probe->InvalidateMappedMemoryRanges(probe->device, 1, &range);
    }
    if (result == VK_SUCCESS && mapped == NULL) {
        result = VK_ERROR_INITIALIZATION_FAILED;
    }
    if (result == VK_SUCCESS) {
        const uint8_t *bytes = mapped;
        report->expected_word = fill_word;
        for (size_t offset = 0; offset < BUFFER_BYTES; offset += sizeof(uint32_t)) {
            memcpy(&report->observed_word, bytes + offset, sizeof(uint32_t));
            if (report->observed_word != fill_word) {
                result = VK_ERROR_UNKNOWN;
                break;
            }
            report->bytes_verified += sizeof(uint32_t);
        }
    }
    probe->UnmapMemory(probe->device, probe->target.memory);
    return result;
}

VkResult ready_direct_vulkan_readback_finish(ReadyDirectVulkanReadback **readback,
                                             uint64_t timeout_ns, ReadyDirectVulkanReadbackReport *report)
{
    if (report == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *report = (ReadyDirectVulkanReadbackReport){0};
    if (readback == NULL || *readback == NULL) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    ReadyDirectVulkanReadback *probe = *readback;
    const uint64_t bounded_timeout = timeout_ns > MAX_WAIT_NS ? MAX_WAIT_NS : timeout_ns;
    VkResult result = probe->WaitForFences(probe->device, 1, &probe->fence, VK_TRUE, bounded_timeout);
    if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) {
        return result;
    }
    if (result == VK_SUCCESS) {
        result = verify_readback(probe, report);
    }
    destroy_readback(probe);
    *readback = NULL;
    return result;
}
