/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* The bookkeeping of vkd3d-proton's descriptor mirror, without a GPU (built and run by descriptor_mirror.py).
 * Threads write descriptors next to each other's, "submissions" collect what changed and copy it to a stand-in
 * for the card's memory. After a thread submitted, everything it wrote before must have arrived. */
#include "descriptor_mirror.c" /* the one of vkd3d-proton */
#include <stdio.h>

enum { THREADS = 6, ROUNDS = 60000, COUNT = 100003, REDZONE = 96 };
static struct vkd3d_descriptor_mirror_state state;
static struct vkd3d_descriptor_mirror mirror, other;
static uint8_t *target;
static pthread_mutex_t lock;
static LONG64 copied, regions, wrong;

/* What the mirror needs of the rest of the library. */
HRESULT vkd3d_create_buffer_explicit_usage(struct d3d12_device *device, VkBufferUsageFlags2KHR usage, VkDeviceSize size,
        const char *tag, VkBuffer *buffer) { return E_FAIL; }
HRESULT vkd3d_allocate_internal_buffer_memory(struct d3d12_device *device, VkBuffer buffer, VkMemoryPropertyFlags flags,
        VkMemoryAllocateFlags allocate_flags, struct vkd3d_device_memory_allocation *allocation) { return E_FAIL; }
void vkd3d_free_device_memory(struct d3d12_device *device, const struct vkd3d_device_memory_allocation *allocation) { }
void vkd3d_memory_transfer_queue_wait_value(struct vkd3d_memory_transfer_queue *queue, uint64_t value) { }
union vkd3d_config_flags vkd3d_config_flags;
HRESULT hresult_from_vk_result(VkResult vr) { return vr ? E_FAIL : S_OK; }

static void submit(void)
{
    struct vkd3d_descriptor_mirror *m;
    unsigned int i;
    size_t j;

    pthread_mutex_lock(&lock);
    for (i = 0; i < state.slot_count; i++)
    {
        if (!(m = state.slots[i].mirror))
            continue;
        vkd3d_descriptor_mirror_collect(&state, m);
        for (j = 0; m == &mirror && j < state.region_count; j++)
        {
            const VkBufferCopy2 *r = &state.regions[j];
            if (r->srcOffset != r->dstOffset || r->srcOffset + r->size > mirror.size)
            {
                InterlockedIncrement64(&wrong);
                continue;
            }
            memcpy(target + r->dstOffset, mirror.host + r->srcOffset, r->size);
            copied += r->size;
            regions++;
        }
    }
    pthread_mutex_unlock(&lock);
}

static DWORD WINAPI writer(void *arg)
{
    unsigned int thread = (unsigned int)(uintptr_t)arg, round, k, first, n, index[5];
    uint32_t seed = 12345 * (thread + 1);

    for (round = 0; round < ROUNDS; round++)
    {
        seed = seed * 1664525 + 1013904223;
        first = seed >> 8;
        n = 1 + (seed >> 3) % 5;
        for (k = 0; k < n; k++)
        {
            _Alignas(32) uint64_t v[4];
            uint8_t *dst;

            /* The neighbors belong to other threads. */
            index[k] = ((first + k) % (COUNT / THREADS)) * THREADS + thread;
            dst = mirror.host + REDZONE + 32 * index[k];
            v[0] = v[1] = v[2] = v[3] = ((uint64_t)thread << 56) | ((uint64_t)round << 8) | k;
            if (seed & 0x1000) /* often what is there already */
            {
                v[0] = round % 5;
                v[1] = v[2] = 7;
                v[3] = round % 3;
            }
            if (seed & 0x2000)
            {
                vkd3d_descriptor_mirror_copy(&state, dst, v, 32, 1);
            }
            else
            {
                memcpy(dst, v, 32);
                vkd3d_descriptor_mirror_mark_va(&state, (uintptr_t)dst, 32);
            }
        }
        if (round % 3)
            continue;
        submit();
        for (k = 0; k < n; k++)
            if (memcmp(target + REDZONE + 32 * index[k], mirror.host + REDZONE + 32 * index[k], 32))
                InterlockedIncrement64(&wrong);
    }
    return 0;
}

static void make(struct vkd3d_descriptor_mirror *m, size_t size, unsigned int slot)
{
    m->size = size;
    m->word_count = ((align64(size, 32) >> 5) + 63) / 64;
    m->summary_count = (m->word_count + 63) / 64;
    m->dirty = calloc(m->word_count + m->summary_count, 8);
    m->summary = m->dirty + m->word_count;
    m->host = _aligned_malloc(size, 64);
    memset(m->host, 0, size);
    m->slot = &state.slots[slot];
    m->slot->mirror = m;
    m->slot->base = m->host;
    m->slot->size = (uint32_t)size;
    state.slot_count = slot + 1;
}

/* Offsets and sizes in descriptors. */
static void expect(const char *what, unsigned int count, const unsigned int (*runs)[2])
{
    unsigned int i;
    bool ok;

    vkd3d_descriptor_mirror_collect(&state, &mirror);
    ok = state.region_count == count;
    for (i = 0; ok && i < count; i++)
        ok = state.regions[i].srcOffset == 32ull * runs[i][0] && state.regions[i].size == 32ull * runs[i][1];
    printf("%s: %s\n", what, ok ? "ok" : "FAILED");
    if (!ok)
        wrong++;
}

int main(void)
{
    static _Alignas(32) uint64_t table[64 * 4];
    const size_t size = REDZONE + 32 * COUNT;
    LARGE_INTEGER begin, end, frequency;
    HANDLE threads[THREADS];
    uint8_t *tables;
    unsigned int i;

    pthread_mutex_init(&lock, NULL);
    make(&other, 2048 * 16, 0);
    make(&mirror, size, 1);
    target = calloc(1, size);
    tables = mirror.host + 32 * 1000;

    vkd3d_descriptor_mirror_mark_range(&mirror, 0, size);
    expect("whole heap", 1, (const unsigned int[][2]){{0, COUNT + REDZONE / 32}});
    expect("nothing twice", 0, NULL);

    vkd3d_descriptor_mirror_mark_range(&mirror, 0, 32);
    vkd3d_descriptor_mirror_mark_range(&mirror, 32 * 11, 32);
    vkd3d_descriptor_mirror_mark_range(&mirror, 32 * 63, 64);
    vkd3d_descriptor_mirror_mark_range(&mirror, 32 * 4096, 32 * 128);
    vkd3d_descriptor_mirror_mark_range(&mirror, size - 1, 1);
    vkd3d_descriptor_mirror_mark_range(&mirror, size, 32);
    expect("runs, near ones merged", 4, (const unsigned int[][2]){{0, 12}, {63, 2}, {4096, 128}, {COUNT + REDZONE / 32 - 1, 1}});

    for (i = 0; i < 256; i++)
        table[i] = i + 1;
    vkd3d_descriptor_mirror_copy(&state, tables, table, 32, 64);
    expect("a new table", 1, (const unsigned int[][2]){{1000, 64}});
    vkd3d_descriptor_mirror_copy(&state, tables, table, 32, 64);
    expect("the same table again", 0, NULL);
    table[4 * 20 + 3]++;
    table[4 * 21]++;
    table[4 * 63]++;
    vkd3d_descriptor_mirror_copy(&state, tables, table, 32, 64);
    expect("only what changed", 2, (const unsigned int[][2]){{1020, 2}, {1063, 1}});
    if (memcmp(tables, table, sizeof(table)))
        wrong++;

    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&begin);
    for (i = 0; i < 2000000; i++)
        vkd3d_descriptor_mirror_copy(&state, mirror.host + REDZONE + 32 * (i % COUNT), table + 4 * (i % 64), 32, 1);
    QueryPerformanceCounter(&end);
    printf("one descriptor: %.1f ns\n", (end.QuadPart - begin.QuadPart) * 1e9 / frequency.QuadPart / 2000000);

    vkd3d_descriptor_mirror_mark_range(&mirror, 0, size);
    submit();
    for (i = 0; i < THREADS; i++)
        threads[i] = CreateThread(NULL, 0, writer, (void *)(uintptr_t)i, 0, NULL);
    WaitForMultipleObjects(THREADS, threads, TRUE, INFINITE);
    submit();
    if (memcmp(target, mirror.host, size))
        wrong++;
    printf("%u threads: %lld bytes in %lld regions, errors %lld\n", THREADS, (long long)copied, (long long)regions, (long long)wrong);
    return wrong ? 1 : 0;
}
