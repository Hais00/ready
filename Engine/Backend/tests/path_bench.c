/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * The same calls on the same card, either in the process that owns the kernel
 * or in an isolated client. Bursts that reach the kernel come first, then work
 * that should not. Only times and counts are printed. */
#define VK_NO_PROTOTYPES
#include "path_bench.h"
#include <libproc.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FUNCTIONS(X) X(DestroyDevice) X(GetDeviceQueue) X(AllocateMemory) X(FreeMemory) X(MapMemory) X(UnmapMemory) \
    X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) X(CreateImage) X(DestroyImage) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CmdFillBuffer) X(CmdPipelineBarrier) X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) \
    X(CreateSemaphore) X(DestroySemaphore) X(QueueSubmit) X(QueueWaitIdle) X(DeviceWaitIdle)
typedef struct {
    VkDevice device;
    VkQueue queue;
    uint32_t family, vram, sysmem;
#define X(name) PFN_vk##name name;
    FUNCTIONS(X)
#undef X
} Gpu;
typedef struct {
    const PathBench *b;
    PFN_vkGetPhysicalDeviceMemoryProperties2 budget;
    PFN_vkCreateDevice create;
    PFN_vkGetDeviceProcAddr resolve;
    VkPhysicalDevice physical;
    uint32_t family, vram, sysmem;
    bool failed;
} Bench;

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static uint64_t cpu_of(pid_t pid)
{
    struct rusage_info_v0 info;
    static mach_timebase_info_data_t base;
    if (!base.denom) mach_timebase_info(&base);
    if (pid <= 0 || proc_pid_rusage(pid, RUSAGE_INFO_V0, (rusage_info_t *)&info)) return 0;
    return (info.ri_user_time + info.ri_system_time) * base.numer / base.denom;
}

typedef struct { uint64_t start, cpu, requests; } Mark;
static Mark mark(const Bench *t)
{
    return (Mark){now(), cpu_of(getpid()) + cpu_of(t->b->owner), t->b->requests ? t->b->requests() : 0};
}

static int order(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void report(const Bench *t, const char *test, Mark from, uint64_t *sample, unsigned n)
{
    if (!n) return;
    const uint64_t wall = now() - from.start;
    const Mark to = mark(t);
    qsort(sample, n, sizeof(*sample), order);
    dprintf(t->b->out, "PATH_BENCH path=%s pass=%u test=%s n=%u wall=%llu p50=%llu p95=%llu p99=%llu max=%llu cpu=%llu requests=%llu\n",
            t->b->path, t->b->pass, test, n, wall, sample[n / 2], sample[n * 95 / 100], sample[n * 99 / 100], sample[n - 1],
            to.cpu - from.cpu, to.requests - from.requests);
}

#define VK(expr) do { VkResult r__ = (expr); if (r__) { \
    dprintf(t->b->out, "PATH_BENCH_FAILED path=%s line=%d result=%d\n", t->b->path, __LINE__, r__); t->failed = true; return; } } while (0)

static bool open_gpu(Bench *t, Gpu *g)
{
    const float priority = 1;
    const VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = t->family, .queueCount = 1, .pQueuePriorities = &priority};
    const VkDeviceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                                     .pQueueCreateInfos = &queue};
    *g = (Gpu){.family = t->family, .vram = t->vram, .sysmem = t->sysmem};
    if (t->create(t->physical, &info, NULL, &g->device)) { t->failed = true; return false; }
#define X(name) g->name = (PFN_vk##name)t->resolve(g->device, "vk" #name); if (!g->name) t->failed = true;
    FUNCTIONS(X)
#undef X
    if (!t->failed) g->GetDeviceQueue(g->device, g->family, 0, &g->queue);
    return !t->failed;
}

static void bench_device(Bench *t)
{
    enum { N = 6 };
    uint64_t made[N], gone[N];
    const Mark from = mark(t);
    for (unsigned i = 0; i < N; ++i) {
        Gpu g;
        uint64_t a = now();
        if (!open_gpu(t, &g)) return;
        uint64_t b = now();
        g.DestroyDevice(g.device, NULL);
        made[i] = b - a;
        gone[i] = now() - b;
    }
    report(t, "device_create", from, made, N);
    report(t, "device_destroy", from, gone, N);
}

/* A burst of allocations, all alive together, then a burst of frees. */
static void bench_memory(Bench *t, Gpu *g, const char *name, bool visible, VkDeviceSize bytes, unsigned n, unsigned rounds)
{
    uint64_t *a = calloc(n * rounds, sizeof(*a)), *f = calloc(n * rounds, sizeof(*f));
    VkDeviceMemory *m = calloc(n, sizeof(*m));
    const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = bytes,
                                       .memoryTypeIndex = visible ? g->sysmem : g->vram};
    const Mark from = mark(t);
    for (unsigned r = 0; r < rounds; ++r) {
        for (unsigned i = 0; i < n; ++i) {
            uint64_t s = now();
            VK(g->AllocateMemory(g->device, &info, NULL, &m[i]));
            if (visible) {
                volatile uint32_t *p;
                VK(g->MapMemory(g->device, m[i], 0, VK_WHOLE_SIZE, 0, (void **)&p));
                p[0] = i;
                p[bytes / 4 - 1] = ~i;
                if (p[0] != i || p[bytes / 4 - 1] != ~i) VK(VK_ERROR_MEMORY_MAP_FAILED);
            }
            a[r * n + i] = now() - s;
        }
        for (unsigned i = 0; i < n; ++i) {
            uint64_t s = now();
            g->FreeMemory(g->device, m[i], NULL);
            f[r * n + i] = now() - s;
        }
    }
    char label[48];
    snprintf(label, sizeof(label), "%s_alloc", name);
    report(t, label, from, a, n * rounds);
    snprintf(label, sizeof(label), "%s_free", name);
    report(t, label, from, f, n * rounds);
    free(a); free(f); free(m);
}

static void bench_objects(Bench *t, Gpu *g)
{
    enum { N = 2000 };
    static const VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 65536,
                                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    static const VkImageCreateInfo image = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {256, 256, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .usage = VK_IMAGE_USAGE_SAMPLED_BIT};
    static const VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    static const VkSemaphoreCreateInfo semaphore = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    uint64_t *s = calloc(N, sizeof(*s));
#define PAIR(label, type, Create, Destroy, info) do { \
    const Mark from = mark(t); \
    for (unsigned i = 0; i < N; ++i) { \
        type object; uint64_t a = now(); \
        VK(g->Create(g->device, &info, NULL, &object)); \
        g->Destroy(g->device, object, NULL); \
        s[i] = now() - a; \
    } \
    report(t, label, from, s, N); } while (0)
    PAIR("buffer_object", VkBuffer, CreateBuffer, DestroyBuffer, buffer);
    PAIR("image_object", VkImage, CreateImage, DestroyImage, image);
    PAIR("fence_object", VkFence, CreateFence, DestroyFence, fence);
    PAIR("semaphore_object", VkSemaphore, CreateSemaphore, DestroySemaphore, semaphore);
#undef PAIR
    if (t->budget) {
        const Mark from = mark(t);
        for (unsigned i = 0; i < N; ++i) {
            VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
            VkPhysicalDeviceMemoryProperties2 info = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &budget};
            uint64_t a = now();
            t->budget(t->physical, &info);
            s[i] = now() - a;
        }
        report(t, "memory_budget_query", from, s, N);
    }
    free(s);
}

typedef struct {
    VkCommandPool pool;
    VkCommandBuffer command;
    VkFence fence;
    VkBuffer buffer;
    VkDeviceMemory memory;
} Work;

static void open_work(Bench *t, Gpu *g, Work *w)
{
    const VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g->family};
    VK(g->CreateCommandPool(g->device, &pool, NULL, &w->pool));
    const VkCommandBufferAllocateInfo command = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = w->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VK(g->AllocateCommandBuffers(g->device, &command, &w->command));
    const VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK(g->CreateFence(g->device, &fence, NULL, &w->fence));
    const VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 65536,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VK(g->CreateBuffer(g->device, &buffer, NULL, &w->buffer));
    VkMemoryRequirements need;
    g->GetBufferMemoryRequirements(g->device, w->buffer, &need);
    const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size,
                                       .memoryTypeIndex = g->vram};
    VK(g->AllocateMemory(g->device, &info, NULL, &w->memory));
    VK(g->BindBufferMemory(g->device, w->buffer, w->memory, 0));
}

static void close_work(Gpu *g, Work *w)
{
    g->DeviceWaitIdle(g->device);
    g->DestroyBuffer(g->device, w->buffer, NULL);
    g->FreeMemory(g->device, w->memory, NULL);
    g->DestroyFence(g->device, w->fence, NULL);
    g->DestroyCommandPool(g->device, w->pool, NULL);
}

static void record(Bench *t, Gpu *g, Work *w, unsigned fills)
{
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    const VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};
    VK(g->BeginCommandBuffer(w->command, &begin));
    for (unsigned i = 0; i < fills; ++i) {
        g->CmdFillBuffer(w->command, w->buffer, 0, 256, i);
        g->CmdPipelineBarrier(w->command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier,
                              0, NULL, 0, NULL);
    }
    VK(g->EndCommandBuffer(w->command));
}

/* Another thread can starve this one for seconds. The limit ends the sample, and
 * a longest wait near the limit is the result. */
static void round_trips(Bench *t, Gpu *g, Work *w, const char *label, unsigned n, uint64_t limit, _Atomic bool *stop)
{
    unsigned done = 0;
    uint64_t *s = calloc(n, sizeof(*s));
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &w->command};
    const Mark from = mark(t);
    for (unsigned i = 0; i < n && now() - from.start < limit; ++i, ++done) {
        uint64_t a = now();
        VK(g->QueueSubmit(g->queue, 1, &submit, w->fence));
        VK(g->WaitForFences(g->device, 1, &w->fence, VK_TRUE, 5000000000ull));
        s[i] = now() - a;
        VK(g->ResetFences(g->device, 1, &w->fence));
    }
    if (stop) *stop = true;
    report(t, label, from, s, done);
    free(s);
}

static void bench_work(Bench *t, Gpu *g)
{
    Work w = {0};
    open_work(t, g, &w);
    if (t->failed) return;
    enum { RECORDS = 40, BURSTS = 50, SUBMITS = 100 };
    uint64_t *s = calloc(BURSTS * SUBMITS, sizeof(*s));
    Mark from = mark(t);
    for (unsigned i = 0; i < RECORDS; ++i) {
        uint64_t a = now();
        record(t, g, &w, 1000);
        s[i] = now() - a;
    }
    report(t, "record_2000_commands", from, s, RECORDS);
    record(t, g, &w, 1);
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO};
    from = mark(t);
    for (unsigned b = 0; b < BURSTS; ++b) {
        for (unsigned i = 0; i < SUBMITS; ++i) {
            uint64_t a = now();
            VK(g->QueueSubmit(g->queue, 1, &submit, VK_NULL_HANDLE));
            s[b * SUBMITS + i] = now() - a;
        }
        VK(g->QueueWaitIdle(g->queue));
    }
    report(t, "submit_burst", from, s, BURSTS * SUBMITS);
    free(s);
    if (!t->failed) round_trips(t, g, &w, "submit_and_wait", 2000, UINT64_MAX, NULL);
    close_work(g, &w);
}

/* Threads that keep the kernel busy with allocations of visible memory. */
typedef struct {
    Bench *t;
    Gpu *g;
    unsigned n;
    _Atomic bool *stop;
    unsigned pause;
    uint64_t *sample;
    uint64_t done;
} Storm;

static void *storm(void *context)
{
    Storm *s = context;
    const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 65536,
                                       .memoryTypeIndex = s->g->sysmem};
    for (unsigned i = 0; s->stop ? !*s->stop : i < s->n; ++i) {
        VkDeviceMemory m;
        uint64_t a = now();
        if (s->g->AllocateMemory(s->g->device, &info, NULL, &m)) { s->t->failed = true; break; }
        s->g->FreeMemory(s->g->device, m, NULL);
        if (s->sample) s->sample[i] = now() - a;
        ++s->done;
        if (s->pause) usleep(s->pause);
    }
    return NULL;
}

static void bench_threads(Bench *t, Gpu *g, const char *label, unsigned threads, unsigned n)
{
    pthread_t id[8];
    Storm work[8];
    uint64_t *s = calloc(threads * n, sizeof(*s));
    const Mark from = mark(t);
    for (unsigned i = 0; i < threads; ++i) {
        work[i] = (Storm){.t = t, .g = g, .n = n, .sample = s + i * n};
        pthread_create(&id[i], NULL, storm, &work[i]);
    }
    for (unsigned i = 0; i < threads; ++i) pthread_join(id[i], NULL);
    report(t, label, from, s, threads * n);
    free(s);
}

/* The case of a game: one thread renders while others load. */
static void watchdog(_Atomic bool *stop, uint64_t limit)
{
    for (const uint64_t from = now(); !*stop && now() - from < limit;) usleep(20000);
    *stop = true;
}

typedef struct { _Atomic bool stop; uint64_t limit; } Guard;
static void *guard(void *context)
{
    Guard *g = context;
    watchdog(&g->stop, g->limit);
    return NULL;
}

static void bench_mixed(Bench *t, Gpu *g, const char *label, unsigned pause)
{
    Work w = {0};
    open_work(t, g, &w);
    if (t->failed) return;
    record(t, g, &w, 1);
    Guard end = {.limit = 4000000000ull}; /* the storm ends even if the renderer never gets its turn */
    pthread_t id[2], guardian;
    pthread_create(&guardian, NULL, guard, &end);
    Storm work[2];
    for (unsigned i = 0; i < 2; ++i) {
        work[i] = (Storm){.t = t, .g = g, .stop = &end.stop, .pause = pause};
        pthread_create(&id[i], NULL, storm, &work[i]);
    }
    usleep(20000);
    const uint64_t began = now();
    round_trips(t, g, &w, label, 2000, 3000000000ull, &end.stop);
    const uint64_t spent = now() - began;
    pthread_join(guardian, NULL);
    for (unsigned i = 0; i < 2; ++i) pthread_join(id[i], NULL);
    dprintf(t->b->out, "PATH_STORM path=%s pass=%u pause=%u allocations=%llu window=%llu\n", t->b->path, t->b->pass, pause,
            work[0].done + work[1].done, spent);
    close_work(g, &w);
}

static void *pair_member(void *context)
{
    Bench *t = context;
    Gpu g;
    if (!open_gpu(t, &g)) return NULL;
    if (t->b->together) t->b->together(t->b->member);
    bench_threads(t, &g, t->b->member ? "pair_b_2_threads" : "pair_a_2_threads", 2, 400);
    g.DestroyDevice(g.device, NULL);
    return NULL;
}

int rk_path_bench(const PathBench *b)
{
    Bench bench = {.b = b}, *t = &bench;
    PFN_vkCreateInstance make = (PFN_vkCreateInstance)b->get(NULL, "vkCreateInstance");
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
    const VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance = NULL;
    if (!make || make(&info, NULL, &instance)) return 1;
#define I(name) PFN_vk##name name = (PFN_vk##name)b->get(instance, "vk" #name)
    I(DestroyInstance); I(EnumeratePhysicalDevices); I(GetPhysicalDeviceMemoryProperties);
    I(GetPhysicalDeviceQueueFamilyProperties);
    t->create = (PFN_vkCreateDevice)b->get(instance, "vkCreateDevice");
    t->resolve = (PFN_vkGetDeviceProcAddr)b->get(instance, "vkGetDeviceProcAddr");
    t->budget = (PFN_vkGetPhysicalDeviceMemoryProperties2)b->get(instance, "vkGetPhysicalDeviceMemoryProperties2");
    uint32_t count = 1;
    if (EnumeratePhysicalDevices(instance, &count, &t->physical) < 0 || count != 1) return 2;
    VkQueueFamilyProperties families[16];
    count = 16;
    GetPhysicalDeviceQueueFamilyProperties(t->physical, &count, families);
    while (t->family < count && !(families[t->family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++t->family;
    VkPhysicalDeviceMemoryProperties heaps;
    GetPhysicalDeviceMemoryProperties(t->physical, &heaps);
    t->vram = t->sysmem = UINT32_MAX;
    for (uint32_t i = heaps.memoryTypeCount; i--;) {
        const VkMemoryPropertyFlags f = heaps.memoryTypes[i].propertyFlags;
        if ((f & 1) && !(f & 2)) t->vram = i;
        if (!(f & 1) && (f & 6) == 6) t->sysmem = i;
    }
    if (t->family >= count || t->vram == UINT32_MAX || t->sysmem == UINT32_MAX) return 3;
    if (!b->pair) {
        bench_device(t);
        Gpu g;
        if (!t->failed && open_gpu(t, &g)) {
            bench_memory(t, &g, "warmup", true, 65536, 64, 1);
            if (!t->failed) bench_memory(t, &g, "vram_64k", false, 65536, 256, 4);
            if (!t->failed) bench_memory(t, &g, "vram_4m", false, 4 << 20, 64, 4);
            if (!t->failed) bench_memory(t, &g, "visible_64k", true, 65536, 256, 4);
            if (!t->failed) bench_memory(t, &g, "visible_2m", true, 2 << 20, 8, 8);
            if (!t->failed) bench_memory(t, &g, "visible_16m", true, 16 << 20, 1, 24);
            if (!t->failed) bench_objects(t, &g);
            if (!t->failed) bench_work(t, &g);
            if (!t->failed) bench_threads(t, &g, "storm_1_thread", 1, 800);
            if (!t->failed) bench_threads(t, &g, "storm_4_threads", 4, 200);
            if (!t->failed) bench_mixed(t, &g, "frame_under_full_storm", 0);
            if (!t->failed) bench_mixed(t, &g, "frame_under_paced_storm", 500);
            g.DestroyDevice(g.device, NULL);
        }
    } else if (b->member >= 0) {
        pair_member(t); /* the other one is another process */
    } else {
        PathBench halves[2] = {*b, *b};
        Bench both[2] = {bench, bench};
        pthread_t id[2];
        for (int i = 0; i < 2; ++i) {
            halves[i].member = i;
            both[i].b = &halves[i];
            pthread_create(&id[i], NULL, pair_member, &both[i]);
        }
        for (int i = 0; i < 2; ++i) { pthread_join(id[i], NULL); t->failed |= both[i].failed; }
    }
    DestroyInstance(instance, NULL);
    dprintf(b->out, "PATH_DONE path=%s pass=%u pair=%d failed=%d\n", b->path, b->pass, b->pair, t->failed);
    return t->failed;
}
