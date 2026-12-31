/* SPDX-License-Identifier: MIT */
#include "../src/ready_module_placement.h"
#include <assert.h>
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    const mach_vm_size_t page = (mach_vm_size_t)getpagesize();
    const mach_vm_size_t mib = 1024 * 1024, code = 16 * mib;
    struct ready_module_reserve reserve = {0};
    assert(!ready_module_reserve_group(UINT64_MAX, page, code, &reserve));
    assert(!ready_module_reserve_group(1, page + 1, code, &reserve));
    assert(!ready_module_reserve_group(1, page, code - 1, &reserve));
    for (unsigned trial = 0; trial < 8; ++trial) {
        mach_vm_address_t text = ready_module_reserve_group((uintptr_t)&main, page, code, &reserve);
        assert(text && reserve.next == text + code && reserve.remaining >= 32 * mib);
        const mach_vm_size_t large = 22 * mib;
        const mach_vm_address_t first = ready_module_take(&reserve, large);
        const mach_vm_address_t next = ready_module_take(&reserve, 2 * mib);
        assert(first == text + code && next == first + large);
        assert(!ready_module_take(&reserve, UINT64_MAX));
        assert(!ready_module_take(&reserve, 0));
        mach_vm_address_t occupied = first;
        assert(mach_vm_allocate(mach_task_self(), &occupied, large, VM_FLAGS_FIXED) != KERN_SUCCESS);
        *(volatile uint32_t *)(uintptr_t)next = 0x52445931;
        // A module may return its own segment before backend shutdown.
        // Another allocator can then legitimately own that exact address.
        assert(mach_vm_deallocate(mach_task_self(), first, large) == KERN_SUCCESS);
        mach_vm_address_t reused = first;
        assert(mach_vm_allocate(mach_task_self(), &reused, large, VM_FLAGS_FIXED) == KERN_SUCCESS);
        *(volatile uint32_t *)(uintptr_t)reused = 0x52445932;
        mach_vm_address_t tail = reserve.next;
        const mach_vm_size_t bytes = reserve.remaining;
        assert(ready_module_release_unused(&reserve) == KERN_SUCCESS);
        assert(!reserve.remaining && !ready_module_take(&reserve, page));
        assert(mach_vm_allocate(mach_task_self(), &tail, bytes, VM_FLAGS_FIXED) == KERN_SUCCESS);
        assert(*(volatile uint32_t *)(uintptr_t)reused == 0x52445932);
        assert(*(volatile uint32_t *)(uintptr_t)next == 0x52445931);
        assert(mach_vm_deallocate(mach_task_self(), tail, bytes) == KERN_SUCCESS);
        assert(mach_vm_deallocate(mach_task_self(), next, 2 * mib) == KERN_SUCCESS);
        assert(mach_vm_deallocate(mach_task_self(), reused, large) == KERN_SUCCESS);
        assert(mach_vm_deallocate(mach_task_self(), text, code) == KERN_SUCCESS);
    }
    mach_vm_address_t base = 0;
    assert(mach_vm_allocate(mach_task_self(), &base, page * 16, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    volatile uint32_t *left = (void *)(uintptr_t)(base + 3 * page);
    volatile uint32_t *right = (void *)(uintptr_t)(base + 7 * page);
    *left = 0x52445931;
    *right = 0x52445932;
    assert(!ready_module_gap(base, base + 16 * page, page));
    assert(mach_vm_deallocate(mach_task_self(), base + 4 * page, 3 * page) == KERN_SUCCESS);
    assert(!ready_module_gap(base, base + 16 * page, 4 * page));
    assert(ready_module_gap(base, base + 16 * page, 3 * page) == base + 4 * page);
    assert(*left == 0x52445931 && *right == 0x52445932);
    assert(!ready_module_data_near(base, page, UINT64_MAX));
    assert(!ready_module_data_near(UINT64_MAX - page, page, page));
    mach_vm_address_t data[24];
    for (size_t i = 0; i < 24; ++i) {
        data[i] = ready_module_data_near(base, page * 16, (i + 1) * page);
        assert(data[i] && (data[i] < base ? base - data[i] : data[i] - base) < (1ull << 30));
        *(volatile uint32_t *)(uintptr_t)data[i] = (uint32_t)i;
    }
    for (size_t i = 0; i < 24; ++i) {
        assert(*(volatile uint32_t *)(uintptr_t)data[i] == i);
        assert(mach_vm_deallocate(mach_task_self(), data[i], (i + 1) * page) == KERN_SUCCESS);
    }
    assert(mach_vm_deallocate(mach_task_self(), base, page * 16) == KERN_SUCCESS);
    printf("module placement page=%llu reserve=8 reuse=8 collision checks and 24 live allocations passed\n",
           (unsigned long long)page);
    return 0;
}
