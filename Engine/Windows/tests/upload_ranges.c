/* SPDX-License-Identifier: GPL-3.0-only */
/* upload_ranges.py includes the production code from the patched recipe. */
#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

#define STATIC_ASSERT(expr) _Static_assert(expr, #expr)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define vkd3d_popcount(x) __builtin_popcount(x)
#include "config_flags.h"
#include "ready_upload.h"
union vkd3d_config_flags vkd3d_config_flags;

static bool fail_alloc;
static bool vkd3d_array_reserve(void **items, size_t *capacity, size_t count, size_t bytes)
{
    if (count <= *capacity) return true;
    if (fail_alloc) return false;
    *capacity = count * 2;
    *items = realloc(*items, *capacity * bytes);
    assert(*items);
    return true;
}
#include "ready_upload_ranges.h"

typedef int HRESULT;
typedef unsigned ULONG, UINT;
typedef uintptr_t ULONG_PTR;
typedef uint64_t UINT64;
#define VKD3D_MEMORY_TRANSFER_COMMAND_BUFFER_COUNT 16u
struct vkd3d_device_memory_allocation { VkDeviceMemory vk_memory; };
#include "state.h"

#define min(a,b) ((a) < (b) ? (a) : (b))
#define max(a,b) ((a) > (b) ? (a) : (b))
#define WRITE_WATCH_FLAG_RESET 1
#define S_OK 0
#define E_FAIL (-1)
#define SUCCEEDED(hr) ((hr) >= 0)
#define FAILED(hr) ((hr) < 0)
#define INFO(...) ((void)0)
#define ERR(...) ((void)0)
static size_t mask_allocations;
static void *vkd3d_malloc(size_t size)
{
    if (fail_alloc) return NULL;
    assert(size == 32 * 1024);
    ++mask_allocations;
    return malloc(size);
}
#define vkd3d_free free
#define VK_CALL(op) ((void)vk_procs, (abort(), VK_ERROR_UNKNOWN))
#define vkd3d_create_buffer_explicit_usage(...) (abort(), E_FAIL)
#define vkd3d_allocate_internal_buffer_memory(...) (abort(), E_FAIL)
#define hresult_from_vk_result(vr) (vr)
#define PAGE 4096u
#define MiB (1u << 20)
struct vkd3d_vk_device_procs { int unused; };
struct d3d12_device {
    struct vkd3d_vk_device_procs vk_procs;
    struct vkd3d_memory_transfer_queue memory_transfers;
};
struct d3d12_command_queue { struct d3d12_device *device; };
typedef struct d3d12_command_list {
    struct d3d12_device *device;
    bool is_recording, is_valid, submit_allocator;
    struct vkd3d_upload_reads upload_reads;
} ID3D12CommandList;
static ID3D12CommandList *d3d12_command_list_from_iface(ID3D12CommandList *list) { return list; }

typedef ID3D12CommandList d3d12_command_list_iface;
typedef void ID3D12PipelineState;
#define impl_from_ID3D12GraphicsCommandList(list) (list)
#define d3d12_command_list_reset_api_state(list, state) ((void)0)
#define d3d12_command_list_reset_internal_state(list) ((void)0)
enum { VKD3D_RESOURCE_RESERVED = 1, VKD3D_RESOURCE_EXTERNAL = 2,
       VKD3D_BATCH_TYPE_COPY_BUFFER_TO_IMAGE = 3 };
struct d3d12_resource {
    struct { struct vkd3d_upload_shadow *upload; uint64_t offset; } mem;
    struct { uint64_t Width; } desc;
    struct { VkBuffer vk_buffer; } res;
    unsigned flags;
};
#define d3d12_resource_is_buffer(src) ((src)->res.vk_buffer != VK_NULL_HANDLE)
struct vkd3d_format {
    bool is_emulated;
    unsigned plane_count, block_width, block_height, byte_count, block_byte_count;
};
struct vkd3d_image_copy_info {
    const struct vkd3d_format *dst_format;
    struct { VkBufferImageCopy2 buffer_image; } copy;
    bool needs_conversion;
    unsigned batch_type;
};

static struct d3d12_device device;
static struct d3d12_command_queue command_queue = { &device };
static struct vkd3d_upload_cache cache;
STATIC_ASSERT(sizeof(struct vkd3d_upload_mask) * VKD3D_UPLOAD_MASK_GROUP == 32u * 1024);
STATIC_ASSERT(sizeof(struct vkd3d_upload_mask) * VKD3D_UPLOAD_CACHE_PAGES == 2u * MiB);
static struct arena {
    struct vkd3d_upload_shadow shadow;
    uint8_t *gpu, *dirty;
    size_t written;
} arenas[2];

static size_t submitted, scanned, batches, waits, submissions;
static bool fail_watch, fail_wait, fail_submit;
static const struct vkd3d_upload_reads *allowed;

static struct arena *owner(const void *p, size_t size, size_t *offset)
{
    for (size_t i = 0; i < ARRAY_SIZE(arenas); ++i) {
        struct arena *a = &arenas[i];
        *offset = (uintptr_t)p - (uintptr_t)a->shadow.base;
        if (*offset < a->shadow.size && size <= a->shadow.size - *offset)
            return a;
    }
    abort();
}

/* A polling operation may touch the whole edge page. A write or reset must
 * fit entirely within a requested interval. Check both independently. */
static bool covered(struct arena *a, size_t offset, size_t size, bool poll)
{
    if (!allowed) return true;
    for (size_t i = 0; i < allowed->count; ++i) {
        const struct vkd3d_upload_range *r = &allowed->ranges[i];
        if (r->buffer != (uint64_t)a->shadow.buffer) continue;
        if (poll ? r->begin < offset + size && offset < r->end :
                r->begin <= offset && offset + size <= r->end)
            return true;
    }
    return false;
}

static int GetWriteWatch(unsigned flags, void *p, size_t size, void **pages, ULONG_PTR *count, ULONG *granule)
{
    size_t offset, n = 0;
    struct arena *a = owner(p, size, &offset);
    assert(!(offset % PAGE) && !(size % PAGE) && size);
    if (fail_watch) return 1;
    for (size_t i = offset; i < offset + size && n < *count; i += PAGE) {
        ++scanned;
        assert(covered(a, i, PAGE, true));
        if (!a->dirty[i / PAGE]) continue;
        pages[n++] = a->shadow.base + i;
        if (flags & WRITE_WATCH_FLAG_RESET) a->dirty[i / PAGE] = 0;
    }
    *count = n;
    *granule = PAGE;
    return 0;
}

static int ResetWriteWatch(void *p, size_t size)
{
    size_t offset;
    struct arena *a = owner(p, size, &offset);
    assert(!(offset % PAGE) && !(size % PAGE) && covered(a, offset, size, false));
    memset(a->dirty + offset / PAGE, 0, size / PAGE);
    return 0;
}

static bool vkd3d_memory_transfer_queue_wait_semaphore(struct vkd3d_memory_transfer_queue *q,
        uint64_t value, uint64_t timeout)
{
    assert(value + VKD3D_MEMORY_TRANSFER_COMMAND_BUFFER_COUNT == q->next_signal_value && timeout == UINT64_MAX);
    ++waits;
    return !fail_wait;
}

static HRESULT vkd3d_memory_transfer_queue_flush_locked(struct vkd3d_memory_transfer_queue *q)
{
    size_t total = 0;
    if (fail_submit) return E_FAIL;
    if (!q->upload_count) return S_OK;
    assert(++batches == waits);
    for (size_t i = 0; i < q->upload_count; ++i) {
        struct arena *a = (struct arena *)q->upload_targets[i];
        const VkBufferCopy2 *r = &q->upload_copies[i];
        assert(r->srcOffset == total && r->size && total + r->size <= 4 * MiB);
        assert(a->written <= r->dstOffset && r->dstOffset + r->size <= a->shadow.size);
        assert(covered(a, r->dstOffset, r->size, false));
        memcpy(a->gpu + r->dstOffset, q->upload_slots[q->command_buffer_index].base + total, r->size);
        a->written = r->dstOffset + r->size;
        total += r->size;
    }
    assert(q->upload_size == total);
    submitted += total;
    q->next_signal_value++;
    q->command_buffer_index = (q->command_buffer_index + 1) % VKD3D_MEMORY_TRANSFER_COMMAND_BUFFER_COUNT;
    return S_OK;
}

static HRESULT vkd3d_memory_transfer_queue_flush(struct vkd3d_memory_transfer_queue *,
        const struct vkd3d_upload_reads *);
#ifdef TEST_UPLOAD_NEON
#define __arm64ec__ 1
#endif
#include "upload.h"

static HRESULT vkd3d_memory_transfer_queue_flush(struct vkd3d_memory_transfer_queue *q,
        const struct vkd3d_upload_reads *reads)
{
    scanned = submitted = 0;
    ++submissions;
    for (size_t i = 0; i < ARRAY_SIZE(arenas); ++i) arenas[i].written = 0;
    allowed = reads && vkd3d_upload_can_filter(q, reads) ? reads : NULL;
    HRESULT hr = vkd3d_flush_uploads(q, reads);
    if (FAILED(hr)) return hr;
    for (size_t i = 0; i < ARRAY_SIZE(arenas); ++i) {
        struct arena *a = &arenas[i];
        if (!allowed) {
            assert(!memcmp(a->gpu, a->shadow.base, a->shadow.size));
            continue;
        }
        for (size_t r = 0; r < reads->count; ++r) {
            const struct vkd3d_upload_range *range = &reads->ranges[r];
            if (range->buffer == (uint64_t)a->shadow.buffer)
                assert(!memcmp(a->gpu + range->begin, a->shadow.base + range->begin, range->end - range->begin));
        }
    }

    /* Every slot is free, lent for one poll, or uniquely owned. */
    unsigned slots = cache.available;
    bool seen[VKD3D_UPLOAD_CACHE_PAGES] = {false};
    assert(slots <= ARRAY_SIZE(seen));
    for (unsigned i = 0; i < cache.available; ++i) {
        size_t n = cache.slots[i] - 1u;
        assert(n < ARRAY_SIZE(seen) && !seen[n]);
        seen[n] = true;
    }
    for (size_t i = 0; i < ARRAY_SIZE(seen); ++i) {
        struct vkd3d_upload_snapshot *s = &cache.snapshots[i];
        if (s->owner) {
            assert(!seen[i] && !cache.pending[i] && s->owner->slot == i + 1);
            if (s->end)
                assert(s->begin < s->end && s->end <= PAGE);
            else
                assert(!s->begin && cache.masks[i / VKD3D_UPLOAD_MASK_GROUP]);
            ++slots;
        } else if (cache.pending[i]) {
            assert(!seen[i]);
            ++slots;
        }
    }
    assert(slots == ARRAY_SIZE(seen));
    return S_OK;
}

static void write_bytes(struct arena *a, size_t offset, size_t size, uint8_t value)
{
    assert(size && offset + size <= a->shadow.size);
    memset(a->shadow.base + offset, value, size);
    memset(a->dirty + offset / PAGE, 1, (offset + size - 1) / PAGE + 1 - offset / PAGE);
}

static void check_masks(void)
{
    const size_t lengths[] = {1, 2, 63, 64, 65, 257, PAGE};
    for (size_t begin = 0; begin < PAGE; ++begin) {
        for (size_t i = 0; i < ARRAY_SIZE(lengths); ++i) {
            struct vkd3d_upload_mask mask = {0};
            const size_t end = min(begin + lengths[i], PAGE);
            assert(!vkd3d_upload_mask_cover(&mask, begin, end));
            assert(vkd3d_upload_mask_cover(&mask, begin, end));
            if (begin) assert(!vkd3d_upload_mask_cover(&mask, 0, begin));
            if (end < PAGE) assert(!vkd3d_upload_mask_cover(&mask, end, PAGE));
            assert(vkd3d_upload_mask_cover(&mask, 0, PAGE));
        }
    }
}

static uint32_t random_value(void)
{
    static uint32_t state = 0xcafe1234u;
    return state = state * 1664525u + 1013904223u;
}

int main(void)
{
    struct vkd3d_memory_transfer_queue *q = &device.memory_transfers;
    struct arena *a = &arenas[0], *b = &arenas[1];
    static uint8_t ring[4 * MiB];
    check_masks();
    q->device = &device;
    q->upload_mode = VKD3D_UPLOAD_CACHED;
    q->upload_cache = &cache;
    q->next_signal_value = VKD3D_MEMORY_TRANSFER_COMMAND_BUFFER_COUNT + 1;
    for (size_t i = 0; i < ARRAY_SIZE(q->upload_slots); ++i) q->upload_slots[i].base = ring;
    for (unsigned i = 0; i < VKD3D_UPLOAD_CACHE_PAGES; ++i) cache.slots[cache.available++] = i + 1;
    for (size_t i = 0; i < ARRAY_SIZE(arenas); ++i) {
        struct arena *memory = &arenas[i];
        size_t size = memory->shadow.size = (i ? 2 : 18) * MiB;
        memory->shadow.buffer = (VkBuffer)(uintptr_t)(0xff00000000000001ull + (i << 32));
        memory->shadow.pages = calloc(size / PAGE, sizeof(*memory->shadow.pages));
        memory->shadow.base = calloc(size, 1);
        memory->dirty = calloc(size / PAGE, 1);
        memory->gpu = calloc(size, 1);
        memory->shadow.next = q->uploads;
        q->uploads = &memory->shadow;
    }

    ID3D12CommandList one = {&device, false, true, true, {.copied = true}}, two = one;
    ID3D12CommandList *lists[] = {&one, &two};
    struct vkd3d_upload_reads *reads = &one.upload_reads, *other = &two.upload_reads;
    const uint64_t key = (uint64_t)a->shadow.buffer;
    assert(!vkd3d_upload_append(reads, key, UINT64_MAX - 1, 16, a->shadow.size));
    assert(!vkd3d_upload_append(reads, key, 1, UINT64_MAX, a->shadow.size));
    assert(!vkd3d_upload_append(reads, key, 0, 0, a->shadow.size));
    fail_alloc = true;
    assert(!vkd3d_upload_append(reads, key, 0, PAGE, a->shadow.size));
    fail_alloc = false;
    assert(vkd3d_upload_append(reads, key, 0, PAGE, a->shadow.size));
    write_bytes(b, 0, b->shadow.size, 0xaa);
    for (unsigned i = 1; i <= 6; ++i) {
        write_bytes(a, 0, 2 * MiB, i);
        assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK);
        assert(scanned == 1 && submitted == PAGE && a->dirty[1] && b->dirty[0]);
    }

    /* Two resource views alias the same underlying VkBuffer. Their
     * copy offsets already include placement. Test both views at once. */
    struct d3d12_resource dst = {0};
    struct d3d12_resource src = {{&a->shadow, 16 * PAGE}, {32 * PAGE}, {a->shadow.buffer}, 0};
    struct d3d12_resource alias = src;
    alias.mem.offset += 16 * PAGE;
    d3d12_command_list_reset_state(&one, NULL);
    assert(!reads->full && !reads->copied && !reads->count);
    d3d12_command_list_track_upload_copy(&one, &dst, &src, 32 * PAGE - 32, 96, NULL);
    d3d12_command_list_track_upload_copy(&one, &dst, &alias, 32 * PAGE, 4096, NULL);
    assert(reads->copied && !reads->full && reads->count == 1);
    assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK);
    assert(scanned == 2 && submitted == 4096 + 32);
    d3d12_command_list_untracked_reads(&one);
    d3d12_command_list_track_upload_copy(&one, &dst, &alias, 32 * PAGE, 1, NULL);
    assert(reads->full);
    d3d12_command_list_reset_state(&one, &device);
    assert(reads->full && !reads->count);
    d3d12_command_list_reset_state(&one, NULL);
    src.flags = VKD3D_RESOURCE_RESERVED;
    d3d12_command_list_track_upload_copy(&one, &dst, &src, 32 * PAGE, 1, NULL);
    assert(reads->full);
    d3d12_command_list_reset_state(&one, NULL);
    d3d12_command_list_track_upload_copy(&one, &dst, &alias, 32 * PAGE - 1, 1, NULL);
    assert(reads->full);
    d3d12_command_list_reset_state(&one, NULL);
    d3d12_command_list_track_upload_copy(&one, &dst, &alias, 64 * PAGE - 1, 2, NULL);
    assert(reads->full);
    d3d12_command_list_reset_state(&one, NULL);
    d3d12_command_list_track_upload_copy(&one, &dst, &dst, 0, 1, NULL);
    assert(reads->copied && !reads->full && !reads->count);
    assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK);
    assert(!scanned && !submitted);

    /* The fast path never allocates validity masks. If the first gap
     * cannot get a mask, only cache coverage may be lost. */
    for (size_t i = 0; i < ARRAY_SIZE(cache.masks); ++i) assert(!cache.masks[i]);
    assert(vkd3d_upload_append(reads, key, 66 * PAGE, 1, a->shadow.size));
    assert(vkd3d_upload_append(reads, key, 66 * PAGE + 2, 1, a->shadow.size));
    fail_alloc = true;
    assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK);
    assert(cache.mask_oom && submitted == 2 && a->dirty[66]);
    fail_alloc = false;
    cache.mask_oom = false; /* simulate normal allocation again for the remaining cases */
    assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK && submitted == 1);
    assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK && !submitted);

    /* Adjacent ranges merge, duplicate and overlapping reads across
     * command lists stage once. Keep two independent gaps in a page. */
    reads->count = 0;
    assert(vkd3d_upload_append(reads, key, PAGE + 3, 10, a->shadow.size));
    assert(vkd3d_upload_append(reads, key, PAGE + 13, 30, a->shadow.size));
    assert(vkd3d_upload_append(other, key, PAGE + 900, 3, a->shadow.size));
    assert(vkd3d_upload_append(other, key, PAGE + 25, 30, a->shadow.size));
    vkd3d_upload_merge(other);
    assert(d3d12_command_queue_flush_transfers(&command_queue, 2, lists) == S_OK);
    assert(scanned == 1 && submitted == 55 && a->dirty[1]);
    write_bytes(a, PAGE + 280, 5, 0x92);
    assert(d3d12_command_queue_flush_transfers(&command_queue, 2, lists) == S_OK && !submitted);
    reads->count = 0;
    assert(vkd3d_upload_append(reads, key, PAGE + 280, 5, a->shadow.size));
    assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK && submitted == 5);

    /* Simulate a recycled slot whose previous contents happen to match
     * the new mapping. Its validity bits must be cleared on the first gap. */
    unsigned reused = cache.slots[cache.available - 1] - 1;
    struct vkd3d_upload_mask *stale = vkd3d_upload_get_mask(&cache, reused);
    memset(stale, 0xff, sizeof(*stale));
    memcpy(cache.bytes[reused], a->shadow.base + 67 * PAGE, PAGE);
    assert(a->gpu[67 * PAGE + 2] != a->shadow.base[67 * PAGE + 2]);

    /* Disjoint one-byte reads straddle an untouched byte. Rewriting
     * only the gap cannot invalidate either byte or hide the new value. */
    reads->count = 0;
    assert(vkd3d_upload_append(reads, key, 67 * PAGE, 1, a->shadow.size));
    assert(vkd3d_upload_append(reads, key, 67 * PAGE + 2, 1, a->shadow.size));
    for (unsigned pass = 0; pass < 4; ++pass) {
        if (pass == 2) write_bytes(a, 67 * PAGE + 1, 1, 0x7d);
        assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK);
        assert(scanned == 1 && submitted == (pass ? 0u : 2u));
    }
    reads->count = 0;
    assert(vkd3d_upload_append(reads, key, 67 * PAGE + 1, 1, a->shadow.size));
    assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK && submitted == 1);

    /* Several rows per page, plus a one-row control. Replaying a closed
     * list must not transfer identical rows or padding. Check promotion
     * to a whole page and reuse of a partial interval after promotion. */
    for (unsigned pitch = 256; pitch <= PAGE; pitch *= 2) {
        const size_t base = 2 * MiB + 1024 * pitch;
        VkBufferImageCopy2 packed = {
            .bufferOffset = base, .bufferRowLength = pitch / 4, .bufferImageHeight = 512,
            .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
            .imageExtent = {37, 512, 1},
        };
        write_bytes(a, base, 512 * pitch, 0x83);
        reads->count = 0;
        assert(vkd3d_upload_append_image(reads, key, &packed, 1, 1, 4, a->shadow.size));
        assert(reads->count == 512 && reads->ranges[1].begin == base + pitch);
        for (unsigned pass = 0; pass < 5; ++pass) {
            const size_t before = batches;
            if (pass == 2) write_bytes(a, base + 148, pitch - 148, 0xb0);
            if (pass == 3) write_bytes(a, base + pitch + 147, 1, 0xb1);
            assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK);
            assert(scanned == 512 * pitch / PAGE);
            assert(submitted == (pass == 0 ? 512 * 148 : pass == 3 ? 148 : 0));
            assert(batches == before + (submitted != 0));
        }

        reads->count = 0;
        assert(vkd3d_upload_append(reads, key, base + 148, pitch - 148, a->shadow.size));
        assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK && submitted == pitch - 148);
        assert(vkd3d_upload_append(reads, key, base, 148, a->shadow.size));
        assert(vkd3d_upload_append(reads, key, base + pitch, 148, a->shadow.size));
        assert(reads->count == 1);
        assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK && !submitted);
        reads->count = 0;
        assert(vkd3d_upload_append(reads, key, base, PAGE, a->shadow.size));
        assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK);
        assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK && !submitted);
        assert(cache.snapshots[a->shadow.pages[base / PAGE].slot - 1].end == PAGE);
        reads->count = 0;
        assert(vkd3d_upload_append(reads, key, base + 63, 66, a->shadow.size));
        assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK && !submitted);
        write_bytes(a, base + 64, 1, 0x90);
        assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK && submitted == 66);
        reads->count = 0;
        assert(vkd3d_upload_append(reads, key, base, PAGE, a->shadow.size));
        assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK && !submitted);
    }

    VkBufferImageCopy2 image = {
        .bufferOffset = 4 * PAGE + 13, .bufferRowLength = 1024, .bufferImageHeight = 9,
        .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
        .imageExtent = {37, 6, 2},
    };
    reads->count = 0;
    assert(vkd3d_upload_append_image(reads, key, &image, 1, 1, 4, a->shadow.size));
    assert(reads->count == 12 && reads->ranges[6].begin == 13 * PAGE + 13);
    assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK);
    assert(scanned == 12 && submitted == 1776);
    assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK && !submitted);
    reads->count = 0;
    image.bufferImageHeight = 12;
    assert(vkd3d_upload_append_image(reads, key, &image, 4, 4, 16, a->shadow.size));
    assert(reads->count == 4 && reads->ranges[1].begin == 5 * PAGE + 13);
    assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK);
    image.imageExtent.depth = UINT32_MAX;
    assert(!vkd3d_upload_append_image(reads, key, &image, 4, 4, 16, a->shadow.size));
    image.bufferRowLength = 0;
    assert(!vkd3d_upload_append_image(reads, key, &image, 4, 4, 16, a->shadow.size));
    image.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    assert(!vkd3d_upload_append_image(reads, key, &image, 1, 1, 4, a->shadow.size));

    /* Full fallback applies to both lists, even if the opaque one is last. */
    other->full = true;
    assert(d3d12_command_queue_flush_transfers(&command_queue, 2, lists) == S_OK && !allowed);
    other->full = false;
    fail_alloc = true;
    assert(d3d12_command_queue_flush_transfers(&command_queue, 2, lists) == S_OK && !allowed);
    fail_alloc = false;
    assert(vkd3d_upload_append(reads, 123, 0, 1, 1));
    vkd3d_upload_merge(reads);
    assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK && !allowed);

    /* Cross write-watch batches, the 4 MiB ring and the cache limit.
     * Hold the entire cache on A, visit B and recover idle slots. */
    reads->count = 0;
    assert(vkd3d_upload_append(reads, key, 0, a->shadow.size, a->shadow.size));
    for (unsigned i = 0; i < 4; ++i) {
        write_bytes(a, 0, a->shadow.size, 0x40 + i);
        assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK);
        assert(submitted == a->shadow.size);
    }
    assert(!cache.available);
    reads->count = 0;
    assert(vkd3d_upload_append(reads, (uint64_t)b->shadow.buffer, 131, 47, b->shadow.size));
    for (unsigned i = 0; i < 192; ++i) {
        write_bytes(b, 132, 1, i);
        assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK);
        assert(submitted <= 47 && scanned == 1);
    }
    assert(cache.available);
    reads->count = 0;
    for (unsigned i = 0; i < VKD3D_UPLOAD_RANGE_LIMIT; ++i)
        assert(vkd3d_upload_append(reads, key, 2 * i, 1, a->shadow.size));
    assert(!vkd3d_upload_append(reads, key, 2 * VKD3D_UPLOAD_RANGE_LIMIT, 1, a->shadow.size));
    write_bytes(a, 0, 2 * PAGE, 0xaa);
    assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK);
    assert(scanned == 2 && submitted == VKD3D_UPLOAD_RANGE_LIMIT);
    assert(d3d12_command_queue_flush_transfers(&command_queue, 1, lists) == S_OK);
    assert(scanned == 2 && !submitted);

    cache.serial = UINT32_MAX - 100;
    for (unsigned pass = 0; pass < 600; ++pass) {
        reads->count = other->count = 0;
        for (size_t i = 0; i < 24; ++i) {
            struct arena *memory = &arenas[(random_value() >> 8) % 2];
            size_t offset = random_value() % (memory->shadow.size - 4 * PAGE);
            size_t size = 1 + random_value() % (4 * PAGE);
            write_bytes(memory, offset, size, random_value() >> 8);
            size_t skip = random_value() % size;
            assert(vkd3d_upload_append((i % 3) ? reads : other, (uint64_t)memory->shadow.buffer,
                    offset + skip, size - skip, memory->shadow.size));
        }
        vkd3d_upload_merge(reads);
        vkd3d_upload_merge(other);
        assert(d3d12_command_queue_flush_transfers(&command_queue, 2, lists) == S_OK);
        if (!(pass % 100)) assert(vkd3d_memory_transfer_queue_flush(q, NULL) == S_OK);
    }
    assert(vkd3d_memory_transfer_queue_flush(q, NULL) == S_OK);
    fail_watch = true;
    assert(vkd3d_memory_transfer_queue_flush(q, reads) == E_FAIL);
    fail_watch = false;
    write_bytes(a, 0, PAGE, 71);
    fail_submit = true;
    assert(vkd3d_memory_transfer_queue_flush(q, NULL) == E_FAIL);
    fail_submit = false;
    write_bytes(a, 0, PAGE, 72);
    fail_wait = true;
    assert(vkd3d_memory_transfer_queue_flush(q, NULL) == E_FAIL);

    /* Touch every slot twice. One 32 KiB allocation per group is the
     * worst case, independent of how many gaps each page has. */
    for (unsigned pass = 0; pass < 2; ++pass)
        for (unsigned i = 0; i < VKD3D_UPLOAD_CACHE_PAGES; ++i) {
            struct vkd3d_upload_mask *mask = vkd3d_upload_get_mask(&cache, i);
            assert(mask == cache.masks[i / VKD3D_UPLOAD_MASK_GROUP] + i % VKD3D_UPLOAD_MASK_GROUP);
        }
    assert(mask_allocations == ARRAY_SIZE(cache.masks));
    for (size_t i = 0; i < ARRAY_SIZE(cache.masks); ++i) free(cache.masks[i]);
    free(reads->ranges);
    free(other->ranges);
    for (size_t i = 0; i < ARRAY_SIZE(arenas); ++i) {
        free(arenas[i].shadow.base);
        free(arenas[i].shadow.pages);
        free(arenas[i].dirty);
        free(arenas[i].gpu);
    }
    printf("UPLOAD simulation passed, %zu flush attempts, %zu transfer batches\n", submissions, batches);
    return 0;
}
