/* SPDX-License-Identifier: MIT
 * Host-only regression test for shared pages and ELF text sealing.
 * KERNEL is the same directory as Engine/Backend/build.py --kernel.
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -Wno-unused-parameter -fblocks \
 *     -DLKL_HOST_CONFIG_POSIX -DLKL_MMU_HOST_ACCESS -DLKL_USER_PAGE_SIZE=65536 \
 *     -I"$KERNEL/lkl/include" -IEngine/Backend/src -IEngine/Backend/openpci -IEngine/Kernel/host-include \
 *     Engine/Backend/tests/driver_memory_test.c -Wl,-dead_strip -o /tmp/driver_memory_test && /tmp/driver_memory_test
 */
#include <assert.h>
#include "ready_driver_memory.c"
#include "ready_lkl_pages.c"

static struct lkl_sem *test_sem(int count) { return calloc(1, 128); }
static struct lkl_mutex *test_mutex(int recursive) { return calloc(1, 80); }
static void test_free_sem(struct lkl_sem *sem) { free(sem); }
static void test_free_mutex(struct lkl_mutex *mutex) { free(mutex); }

static int closed_flags;
long lkl_syscall(long number, long *params)
{
    assert(number == __lkl__NR_close && params[0] == 17);
    ++closed_flags;
    return 0;
}

static void check_pins(void)
{
    struct lkl_host_operations ops = {
        .sem_alloc = test_sem, .mutex_alloc = test_mutex, .sem_free = test_free_sem, .mutex_free = test_free_mutex,
    };
    unsetenv("READY_DRIVER_MEMLOCK");
    assert(!ready_driver_memory_start(&ops) && !memory.count);
    assert(ops.sem_alloc == test_sem);
    setenv("READY_DRIVER_MEMLOCK", "1", 1);
    assert(ready_driver_memory_start(&ops));
    const size_t initial = memory.wired;
    struct lkl_sem *sems[50];
    for (unsigned i = 0; i < 50; i++) sems[i] = ops.sem_alloc(1);
    struct lkl_mutex *mutex = ops.mutex_alloc(1);
    assert(memory.wired > initial);
    for (unsigned i = 0; i < 49; i++) ops.sem_free(sems[i]);
    ops.mutex_free(mutex);
    assert(memory.wired > initial);
    ops.sem_free(sems[49]);
    assert(memory.wired == initial);

    /* Darwin may reject locking an RX page. Exercise the loader's RW -> RX order. */
    const size_t length = 20u << 20;
    void *map = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(map != MAP_FAILED);
    ready_driver_pin_image(map, length, "test");
    assert(memory.wired == initial + length);
    assert(mprotect(map, length, PROT_READ | PROT_EXEC) == 0);
    ready_driver_verify_images();
    const size_t budget = ready_driver_kernel_budget();
    assert(budget + memory.images + CONTROL_RESERVE == LOCK_BUDGET);
#if __has_feature(address_sanitizer)
    /* ASan replaces mlock and munlock with no-ops. Still check reference
     * counting, limits, lifecycle, and DMA ownership under the sanitizer. */
    puts("physical residency check skipped under ASan");
#else
    int flags[8192];
    mach_vm_size_t count = sizeof(flags) / sizeof(flags[0]);
    assert(mach_vm_page_range_query(mach_task_self(), (uintptr_t)map, length,
                                    (uintptr_t)flags, &count) == KERN_SUCCESS);
    assert(count == length / memory.page);
    for (unsigned i = 0; i < count; ++i) assert(flags[i] & VM_PAGE_QUERY_PAGE_WIRED);
#endif
    unsigned skipped = memory.skipped;
    ready_driver_pin_image((char *)map + length, LOCK_BUDGET, "over-budget");
    assert(memory.skipped == skipped + 1 && memory.wired == initial + length);
    assert(ready_driver_unpin(map) && memory.wired == initial);
#if !__has_feature(address_sanitizer)
    assert(mach_vm_page_range_query(mach_task_self(), (uintptr_t)map, length,
                                    (uintptr_t)flags, &count) == KERN_SUCCESS);
    assert(count == length / memory.page);
    for (unsigned i = 0; i < count; ++i) assert(!(flags[i] & VM_PAGE_QUERY_PAGE_WIRED));
#endif
    assert(munmap(map, length) == 0);
    ready_driver_memory_stop();
    assert(ops.sem_alloc == test_sem && ops.mutex_free == test_free_mutex && !memory.count);
}

static void check_kernel_pages(void)
{
    const size_t page = LKL_USER_PAGE_SIZE;
    const size_t length = 6 * page;
    unsigned char *ram = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(ram != MAP_FAILED);
    scan.base = (uintptr_t)ram;
    scan.count = length / page;
    scan.page = (size_t)getpagesize();
    scan.pages = calloc(scan.count, sizeof(*scan.pages));
    scan.dma = calloc(scan.count, sizeof(*scan.dma));
    assert(scan.pages && scan.dma);
    scan.budget = TABLE_RESERVE + page + page / 2;
    memset(ram, 1, length);

    /* A partial overlap with either DMA window excludes the whole guest page. */
    mark_dma(scan.base - page, page + 1);
    mark_dma(scan.base + length - 1, 2 * page);
    assert(scan.dma[0] && scan.dma[5] && !scan.dma[1] && !scan.dma[4]);
    visit_page(0, PAGE_SLAB, false);
    visit_page(5, PAGE_TABLE, false);
    visit_page(1, PAGE_BUDDY | PAGE_SLAB, false);
    visit_page(2, PAGE_MAPPED | PAGE_SLAB, false);
    visit_page(3, PAGE_OFFLINE, false);
    visit_page(4, 0, false);
    assert(!scan.locked);

    visit_page(1, PAGE_SLAB, true);
    assert(!scan.locked);
    visit_page(1, PAGE_SLAB, false);
    visit_page(1, PAGE_SLAB, false);
    assert(scan.locked == page && scan.added == page);
    visit_page(2, PAGE_SLAB, false);
    assert(scan.locked == page && scan.missed == page);
    int observations[16] = {VM_PAGE_QUERY_PAGE_PAGED_OUT, VM_PAGE_QUERY_PAGE_WIRED,
                            VM_PAGE_QUERY_PAGE_PRESENT, VM_PAGE_QUERY_PAGE_SPECULATIVE};
    protect_resident(3, false, observations, false);
    assert(scan.pages[3].seen_out == 1 && scan.locked == page);
    observations[0] = VM_PAGE_QUERY_PAGE_PRESENT | VM_PAGE_QUERY_PAGE_REF;
    protect_resident(3, false, observations, false);
    assert(scan.pages[3].pinned == 1 && scan.returned == scan.page);
    visit_page(3, PAGE_MAPPED, true);
    assert(!scan.pages[3].pinned && !scan.pages[3].seen_out);
    visit_page(2, PAGE_TABLE, false);
    assert(scan.locked == 2 * page);
    mark_dma(scan.base + page, page);
    visit_page(1, PAGE_SLAB, false);
    visit_page(2, PAGE_BUDDY, false);
    assert(!scan.locked && scan.removed == 2 * page + scan.page);
    visit_page(4, PAGE_TABLE, false);
    assert(scan.locked == page);
    flags_fd = 17; /* Shutdown in the middle of a pass. */
    ready_driver_lkl_stop();
    assert(closed_flags == 1 && flags_fd < 0);
    assert(!atomic_load(&kernel_usage));
    assert(munmap(ram, length) == 0);
}

int main(void)
{
    check_pins();
    check_pins();
    check_kernel_pages();
    puts("driver memory ok");
}
