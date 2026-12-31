// SPDX-License-Identifier: GPL-3.0-only
// No external GPU, game or window. Compile from the repository root with
// VULKAN_HEADERS pointing to the Vulkan include directory.
// xcrun clang -O1 -fobjc-arc -fsanitize=address,undefined -ffunction-sections \
//   -fvisibility=hidden -isystem "$VULKAN_HEADERS" -ISources/ReadyTelemetry/include \
//   -Wl,-dead_strip -framework Metal -framework QuartzCore -framework AppKit \
//   -framework IOSurface -o /tmp/framebuffer-copy Engine/Host/DirectVulkan/tests/framebuffer-copy.m
// /tmp/framebuffer-copy
#ifdef NDEBUG
#error Run the fallback tests with assertions enabled.
#endif

// Exercise the actual private setup and teardown with Vulkan and Metal test
// doubles. A failed Vulkan call may leave an unusable handle in its output.
#import "../ReadyVulkanPresent.m"
#include <assert.h>

// Only a game on the owner's monitor has a port, and no test here has one.
const ReadyPortAPI *ready_port_api_v1(void) { return NULL; }

typedef struct
{
    unsigned stop, call, buffers, memory, pools, copies, allocations, queue_family;
    uint64_t bytes;
    bool metal;
} counters;
static counters test;

static bool fail(void)
{
    return ++test.call == test.stop;
}
#define CHECK_CALL()                                                                                                 \
    do                                                                                                               \
    {                                                                                                                \
        if (fail())                                                                                                  \
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;                                                                    \
    } while (0)
#define ID(t, n) ((t)(uintptr_t)(n))

@interface TestSurface : NSObject
@end
@implementation TestSurface
- (id<MTLDevice>)device
{
    return (id<MTLDevice>)self;
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)size options:(MTLResourceOptions)options
{
    assert(size == 1920 * 1080 * 4 && options == MTLResourceStorageModeShared);
    if (fail())
        return nil;
    test.metal = true;
    return (id<MTLBuffer>)[NSObject new];
}
@end

static VkResult make_pool(VkDevice d, const VkCommandPoolCreateInfo *p, const VkAllocationCallbacks *a,
                          VkCommandPool *out)
{
    *out = ID(VkCommandPool, 999);
    CHECK_CALL();
    assert(p->queueFamilyIndex == test.queue_family);
    ++test.pools;
    *out = ID(VkCommandPool, 1);
    return VK_SUCCESS;
}
static void destroy_pool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a)
{
    assert(p == ID(VkCommandPool, 1) && test.pools == 1);
    --test.pools;
}
static VkResult commands(VkDevice d, const VkCommandBufferAllocateInfo *p, VkCommandBuffer *out)
{
    CHECK_CALL();
    assert(p->commandBufferCount == 3 && p->commandPool == ID(VkCommandPool, 1));
    for (unsigned i = 0; i < 3; i++)
        out[i] = ID(VkCommandBuffer, i + 1);
    return VK_SUCCESS;
}
static VkResult buffer(VkDevice d, const VkBufferCreateInfo *p, const VkAllocationCallbacks *a, VkBuffer *out)
{
    *out = ID(VkBuffer, 999);
    CHECK_CALL();
    assert(p->size == 1920 * 1080 * 4);
    *out = ID(VkBuffer, ++test.buffers);
    return VK_SUCCESS;
}
static void destroy_buffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a)
{
    assert(test.buffers && (uintptr_t)b <= 3);
    --test.buffers;
}
static void requirements(VkDevice d, VkBuffer b, VkMemoryRequirements *r)
{
    *r = (VkMemoryRequirements){.size = 1920 * 1080 * 4, .memoryTypeBits = 3};
}
static VkResult allocate(VkDevice d, const VkMemoryAllocateInfo *p, const VkAllocationCallbacks *a,
                         VkDeviceMemory *out)
{
    *out = ID(VkDeviceMemory, 999);
    CHECK_CALL();
    assert(p->memoryTypeIndex == 1);
    *out = ID(VkDeviceMemory, ++test.memory);
    test.allocations++;
    test.bytes += p->allocationSize;
    return VK_SUCCESS;
}
static void free_memory_test(VkDevice d, VkDeviceMemory b, const VkAllocationCallbacks *a)
{
    assert(test.memory && (uintptr_t)b <= 3);
    --test.memory;
}
static VkResult bind_buffer(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize offset)
{
    CHECK_CALL();
    return VK_SUCCESS;
}
static VkResult map(VkDevice d, VkDeviceMemory m, VkDeviceSize offset, VkDeviceSize length, VkMemoryMapFlags f,
                    void **out)
{
    CHECK_CALL();
    *out = &test;
    return VK_SUCCESS;
}
static VkResult begin(VkCommandBuffer c, const VkCommandBufferBeginInfo *i)
{
    CHECK_CALL();
    return VK_SUCCESS;
}
static VkResult end(VkCommandBuffer c)
{
    CHECK_CALL();
    return VK_SUCCESS;
}
static void barrier(VkCommandBuffer c, VkPipelineStageFlags s, VkPipelineStageFlags t, VkDependencyFlags f,
                    uint32_t m, const VkMemoryBarrier *ma, uint32_t b, const VkBufferMemoryBarrier *ba, uint32_t i,
                    const VkImageMemoryBarrier *ia)
{
}
static void copy_image(VkCommandBuffer c, VkImage image, VkImageLayout l, VkBuffer b, uint32_t n,
                       const VkBufferImageCopy *r)
{
    assert(n == 1 && (uintptr_t)c == (uintptr_t)b && r->imageExtent.width == 1920 && r->imageExtent.height == 1080);
    test.copies++;
}

// Pool and command allocation, six operations per image, then the Metal upload.
enum
{
    LastStep = 2 + 3 * 6 + 1
};
static void check(unsigned fail_at, bool transfer, bool no_memory)
{
    test = (counters){.stop = fail_at, .queue_family = transfer ? 4 : 2};
    device_record d = {.queue_family = 2,
                       .transfer_family = 4,
                       .transfer_queue = transfer ? ID(VkQueue, 2) : VK_NULL_HANDLE,
                       .CreateCommandPool = make_pool,
                       .DestroyCommandPool = destroy_pool,
                       .AllocateCommandBuffers = commands,
                       .CreateBuffer = buffer,
                       .DestroyBuffer = destroy_buffer,
                       .GetBufferMemoryRequirements = requirements,
                       .AllocateMemory = allocate,
                       .FreeMemory = free_memory_test,
                       .BindBufferMemory = bind_buffer,
                       .MapMemory = map,
                       .BeginCommandBuffer = begin,
                       .EndCommandBuffer = end,
                       .CmdPipelineBarrier = barrier,
                       .CmdCopyImageToBuffer = copy_image};
    d.memory.memoryTypeCount = no_memory ? 0 : 2;
    d.memory.memoryTypes[0].propertyFlags =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    d.memory.memoryTypes[1].propertyFlags =
        d.memory.memoryTypes[0].propertyFlags | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    ready_surface surface = {.layer = (CAMetalLayer *)[TestSurface new]};
    ready_swapchain *s = calloc(1, sizeof(*s));
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    s->surface = &surface;
    s->device = &d;
    s->count = 3;
    s->copy_lock = &lock;
    s->extent = (VkExtent2D){1920, 1080};
    assert(!s->upload && !s->pool && !s->staging[0] && !s->mapped[0]);
    VkResult expected = no_memory || fail_at == LastStep ? VK_ERROR_OUT_OF_HOST_MEMORY
                        : fail_at                        ? VK_ERROR_OUT_OF_DEVICE_MEMORY
                                                         : VK_SUCCESS;
    // The setup must run once, even if the first fallback attempts race.
    dispatch_apply(5, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^(size_t i) {
      @autoreleasepool
      {
          assert(ensure_framebuffer_copy(s) == expected);
      }
    });
    if (!no_memory && !fail_at)
    {
        assert(test.call == LastStep && test.copies == 3 && test.allocations == 3 && test.metal &&
               test.bytes == 24883200);
    }
    else if (!no_memory)
        assert(test.call == fail_at);
    __weak id weakUpload = s->upload;
    free_swapchain(s);
    assert(!test.buffers && !test.pools && !test.memory && !weakUpload);
    pthread_mutex_destroy(&lock);
}

void ready_pyrowave_destroy(ReadyPyroWave *codec)
{
    assert(!codec);
}

void ready_gpu_frame_destroy(ReadyGPUFrameClock *clock)
{
    assert(!clock);
}

void ready_telemetry_writer_close(ReadyTelemetryShared *t)
{
    assert(!t);
}

int main(void)
{
    @autoreleasepool
    {
        for (int i = 0; i <= LastStep; i++)
            for (unsigned q = 0; q < 2; q++)
                check(i, q, false);
        check(0, false, true);
        puts("45 tests passed, including 21 injected failures on two queues and concurrent initialization");
    }
}
