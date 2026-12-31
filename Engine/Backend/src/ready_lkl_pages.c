/* SPDX-License-Identifier: MIT
 * Host residency for Linux CPU metadata. The existing firmware worker owns
 * the scan. LKL uses an identity physical map and 64 KiB Linux pages. Each
 * Linux page can contain several independently resident Darwin VM pages.
 */
#include "ready_driver_memory.h"
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "lkl_openpci_bridge.h"
#include <lkl/linux/fcntl.h>

/* Stable Linux /proc/kpageflags ABI (include/uapi/linux/kernel-page-flags.h). */
#define PAGE_SLAB    (UINT64_C(1) << 7)
#define PAGE_BUDDY   (UINT64_C(1) << 10)
#define PAGE_MAPPED  (UINT64_C(1) << 11)
#define PAGE_NOPAGE  (UINT64_C(1) << 20)
#define PAGE_OFFLINE (UINT64_C(1) << 23)
#define PAGE_TABLE   (UINT64_C(1) << 26)

#define SCAN_PAGES 512
#define SCAN_SLICE_NS UINT64_C(250000)
#define SCAN_INTERVAL_NS UINT64_C(5000000000)
#define TABLE_RESERVE (2u << 20)
#define RETURN_RESERVE (4u << 20)

extern int lkl_cpu_get(void);
extern void lkl_cpu_put(void);

/* One bit per Darwin subpage of a Linux page. Remember only observations
 * within a continuous run of kernel metadata. The rest of Linux RAM is
 * outside this policy, including all app-visible mappings. */
struct kernel_page {
    uint16_t pinned;
    uint16_t seen_out;
};

static struct {
    uintptr_t base;
    size_t count, cursor, page, budget, locked;
    struct kernel_page *pages;
    uint8_t *dma;
    uint64_t next_ns;
    size_t slab, tables, paged_out, returned, verified, already_wired, added, removed, missed;
    unsigned errors;
} scan;
static long flags_fd = -1;

static void close_flags(void)
{
    if (flags_fd >= 0) (void)lkl_sys_close((unsigned)flags_fd);
    flags_fd = -1;
}

static void mark_dma(uintptr_t start, uint64_t length)
{
    uintptr_t end = scan.base + scan.count * LKL_USER_PAGE_SIZE;
    if (!length || start >= end || start > UINTPTR_MAX - length || start + length <= scan.base) return;
    size_t first = start > scan.base ? (start - scan.base) / LKL_USER_PAGE_SIZE : 0;
    uintptr_t last = start + length < end ? start + length : end;
    memset(scan.dma + first, 1, (last - 1 - scan.base) / LKL_USER_PAGE_SIZE + 1 - first);
}

/* Only take the LKL CPU to snapshot the bridge. All Mach queries, mlock,
 * munlock and allocation happen outside the ownership interval. */
static bool snapshot_dma(const lkl_openpci_bridge *bridge)
{
    memset(scan.dma, 0, scan.count);
    if (lkl_cpu_get() < 0) return false;
    mark_dma(bridge->dma_window_host, bridge->dma_window_bytes);
    for (size_t i = 0; i < bridge->dma_capacity; ++i) {
        const lkl_openpci_dma_region *region = &bridge->dma_regions[i];
        if (region->buffer) mark_dma(region->host_base, region->bytes);
    }
    lkl_cpu_put();
    return true;
}

/* Group adjacent subpages into one system call. Never alter the guest's
 * page data, protection or virtual mapping, even if it is reused mid-scan. */
static void change_pins(size_t index, uint16_t mask, bool add, size_t limit)
{
    while (mask) {
        const unsigned first = (unsigned)__builtin_ctz(mask);
        unsigned end = first + 1;
        while (mask & (1u << end)) ++end;
        const uint16_t run = (uint16_t)((1u << end) - (1u << first));
        mask &= ~run;
        void *base = (void *)(scan.base + index * LKL_USER_PAGE_SIZE + first * scan.page);
        size_t bytes = (end - first) * scan.page;
        if (add && scan.locked + bytes > limit) {
            scan.missed += bytes;
            continue;
        }
        if ((add ? mlock(base, bytes) : munlock(base, bytes)) != 0) {
            if (++scan.errors <= 3)
                fprintf(stderr, "READY_DRIVER_LKL %s_failed errno=%d bytes=%zu\n", add ? "lock" : "unlock", errno, bytes);
            continue;
        }
        if (add) {
            scan.pages[index].pinned |= run;
            scan.locked += bytes;
            scan.added += bytes;
        } else {
            scan.pages[index].pinned &= ~run;
            scan.locked -= bytes;
            scan.removed += bytes;
        }
    }
}

static void protect_resident(size_t index, bool table, const int *dispositions, bool pressure)
{
    struct kernel_page *page = &scan.pages[index];
    uint16_t candidates = 0;
    for (unsigned j = 0; j < LKL_USER_PAGE_SIZE / scan.page; ++j) {
        const int state = dispositions[j];
        const uint16_t bit = (uint16_t)(1u << j);
        if (state & VM_PAGE_QUERY_PAGE_PAGED_OUT) {
            scan.paged_out += scan.page;
            page->seen_out |= bit;
        } else if (state & VM_PAGE_QUERY_PAGE_WIRED) {
            if (page->pinned & bit) scan.verified += scan.page;
            else scan.already_wired += scan.page;
        } else if ((state & VM_PAGE_QUERY_PAGE_PRESENT) && (state & VM_PAGE_QUERY_PAGE_REF) &&
                   !(state & (VM_PAGE_QUERY_PAGE_FICTITIOUS | VM_PAGE_QUERY_PAGE_REUSABLE |
                              VM_PAGE_QUERY_PAGE_SPECULATIVE))) {
            candidates |= bit;
        }
    }
    /* A reference can be old. Keep headroom for page tables and for pages
     * that we actually saw come back from the pager between two passes. */
    candidates &= ~page->pinned;
    if (!pressure && candidates) {
        size_t limit = scan.budget;
        if (!table) limit = limit > TABLE_RESERVE ? limit - TABLE_RESERVE : 0;
        const uint16_t returned = candidates & page->seen_out;
        change_pins(index, returned, true, limit);
        scan.returned += (size_t)__builtin_popcount(returned & page->pinned) * scan.page;
        page->seen_out &= ~page->pinned;
        if (!table) limit -= limit / 4 < RETURN_RESERVE ? limit / 4 : RETURN_RESERVE;
        change_pins(index, candidates & ~returned, true, limit);
    }
    const size_t bytes = (size_t)__builtin_popcount(page->pinned) * scan.page;
    if (table) scan.tables += bytes;
    else scan.slab += bytes;
}

static void visit_page(size_t index, uint64_t flags, bool pressure)
{
    if (scan.dma[index] || !(flags & (PAGE_TABLE | PAGE_SLAB)) ||
        (flags & (PAGE_BUDDY | PAGE_MAPPED | PAGE_NOPAGE | PAGE_OFFLINE))) {
        scan.pages[index].seen_out = 0;
        change_pins(index, scan.pages[index].pinned, false, 0);
        return;
    }
    int dispositions[16];
    const size_t pages = LKL_USER_PAGE_SIZE / scan.page;
    mach_vm_size_t count = pages;
    kern_return_t result = mach_vm_page_range_query(mach_task_self(),
        scan.base + index * LKL_USER_PAGE_SIZE, LKL_USER_PAGE_SIZE,
        (mach_vm_address_t)dispositions, &count);
    if (result != KERN_SUCCESS || count != pages) {
        ++scan.errors;
        return;
    }
    protect_resident(index, (flags & PAGE_TABLE) != 0, dispositions, pressure);
}

/* One small slice between firmware requests. Keep the CPU hold for a
 * kpageflags read short even with a large guest or many driver objects. */
void ready_driver_lkl_step(const lkl_openpci_bridge *bridge, uint64_t now_ns, bool pressure)
{
    if (now_ns < scan.next_ns) return;
    if (!scan.pages) {
        if (!bridge->manage_memory) return;
        size_t budget = ready_driver_kernel_budget();
        if (!budget) return;
        scan.page = (size_t)getpagesize();
        scan.base = bridge->ram_host;
        scan.count = bridge->ram_bytes / LKL_USER_PAGE_SIZE;
        scan.budget = budget;
        if (!scan.base || !scan.count || bridge->dma_window_bytes >= bridge->ram_bytes ||
            scan.base % LKL_USER_PAGE_SIZE || scan.base > UINTPTR_MAX - bridge->ram_bytes ||
            !scan.page || LKL_USER_PAGE_SIZE % scan.page || LKL_USER_PAGE_SIZE / scan.page > 16) {
            scan.next_ns = UINT64_MAX;
            return;
        }
        scan.pages = calloc(scan.count, sizeof(*scan.pages));
        scan.dma = calloc(scan.count, sizeof(*scan.dma));
        if (!scan.pages || !scan.dma) {
            ready_driver_lkl_stop();
            scan.next_ns = UINT64_MAX;
            return;
        }
    }

    if (!scan.cursor) {
        if (!snapshot_dma(bridge)) return;
        flags_fd = lkl_sys_open("/proc/kpageflags", LKL_O_RDONLY, 0);
        scan.slab = scan.tables = scan.paged_out = scan.already_wired = 0;
        scan.added = scan.removed = scan.missed = scan.returned = scan.verified = 0;
    }
    uint64_t flags[SCAN_PAGES];
    size_t n = scan.count - scan.cursor;
    if (n > SCAN_PAGES) n = SCAN_PAGES;
    const size_t bytes = n * sizeof(*flags);
    const uint64_t pfn = scan.base / LKL_USER_PAGE_SIZE + scan.cursor;
    long read_bytes = flags_fd < 0 ? flags_fd :
        lkl_sys_pread64((unsigned)flags_fd, (char *)flags, bytes, pfn * sizeof(*flags));
    if (read_bytes != (long)bytes) {
        if (++scan.errors <= 3) fprintf(stderr, "READY_DRIVER_LKL kpageflags=%ld expected=%zu\n", read_bytes, bytes);
        close_flags();
        scan.cursor = 0;
        scan.next_ns = now_ns + SCAN_INTERVAL_NS;
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        visit_page(scan.cursor++, flags[i], pressure);
        if ((i % 8) == 7 && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - now_ns >= SCAN_SLICE_NS) break;
    }
    ready_driver_kernel_usage(scan.locked);
    if (scan.cursor == scan.count) {
        close_flags();
        fprintf(stderr, "READY_DRIVER_LKL budget_bytes=%zu locked_bytes=%zu slab_bytes=%zu table_bytes=%zu "
                "metadata_paged_out_bytes=%zu already_wired_bytes=%zu added_bytes=%zu removed_bytes=%zu "
                "returned_locked_bytes=%zu verified_previous_bytes=%zu over_budget_bytes=%zu errors=%u\n",
                scan.budget, scan.locked, scan.slab, scan.tables, scan.paged_out, scan.already_wired,
                scan.added, scan.removed, scan.returned, scan.verified, scan.missed, scan.errors);
        scan.cursor = 0;
        scan.next_ns = now_ns + SCAN_INTERVAL_NS;
    }
}

void ready_driver_lkl_stop(void)
{
    close_flags();
    if (scan.pages)
        for (size_t i = 0; i < scan.count; ++i)
            if (scan.pages[i].pinned) change_pins(i, scan.pages[i].pinned, false, 0);
    ready_driver_kernel_usage(scan.locked);
    free(scan.dma);
    free(scan.pages);
    memset(&scan, 0, sizeof(scan));
}
