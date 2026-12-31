/* SPDX-License-Identifier: MIT */
#pragma once

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>

/* Initial module storage must survive LKL startup. Reserve one demand-
 * paged range before the kernel and driver allocate their larger heaps.
 * The prefix is code. Ownership of individual data mappings is transferred
 * to the module loader, leaving only the untouched suffix to release. */
struct ready_module_reserve {
    mach_vm_address_t next;
    mach_vm_size_t remaining;
    unsigned failed;
};

static inline mach_vm_address_t ready_module_reserve_group(mach_vm_address_t anchor,
                                                           mach_vm_size_t page,
                                                           mach_vm_size_t code,
                                                           struct ready_module_reserve *reserve)
{
    const mach_vm_size_t mib = UINT64_C(1) << 20;
    const mach_vm_size_t data[] = {64 * mib, 32 * mib, 0};
    if (!reserve || !anchor || !page || (page & (page - 1)) || page > mib ||
        !code || code % page || code > 64 * mib || anchor > UINT64_MAX - (page - 1)) return 0;
    *reserve = (struct ready_module_reserve){0};
    const mach_vm_address_t aligned = (anchor + page - 1) & ~(page - 1);
    for (unsigned i = 0; i < sizeof(data) / sizeof(*data); ++i) {
        const mach_vm_size_t length = code + data[i];
        for (mach_vm_size_t step = 8 * mib; step <= 1024 * mib; step += 4 * mib) {
            for (int before = 0; before < 2; ++before) {
                if (before ? aligned <= step + length : aligned > UINT64_MAX - step - length) continue;
                mach_vm_address_t address = before ? aligned - step - length : aligned + step;
                if (mach_vm_allocate(mach_task_self(), &address, length, VM_FLAGS_FIXED) != KERN_SUCCESS) {
                    ++reserve->failed;
                    continue;
                }
                reserve->next = address + code;
                reserve->remaining = data[i];
                return address;
            }
        }
    }
    return 0;
}

static inline mach_vm_address_t ready_module_take(struct ready_module_reserve *reserve, mach_vm_size_t bytes)
{
    if (!bytes || bytes > reserve->remaining || reserve->next > UINT64_MAX - bytes) return 0;
    mach_vm_address_t address = reserve->next;
    reserve->next += bytes;
    reserve->remaining -= bytes;
    return address;
}

static inline kern_return_t ready_module_release_unused(struct ready_module_reserve *reserve)
{
    kern_return_t result = KERN_SUCCESS;
    if (reserve->remaining)
        result = mach_vm_deallocate(mach_task_self(), reserve->next, reserve->remaining);
    if (result == KERN_SUCCESS) *reserve = (struct ready_module_reserve){0};
    return result;
}

/* Find a vacant host range without replacing mappings. mach_vm_region is
 * advisory only. A mapping can appear before the fixed allocation, which
 * must fail safely in that case. All bounds are host-page aligned. */
static inline mach_vm_address_t ready_module_gap(mach_vm_address_t start,
                                                 mach_vm_address_t end,
                                                 mach_vm_size_t bytes)
{
    if (!start || !bytes) return 0;
    for (mach_vm_address_t cursor = start; cursor < end && bytes <= end - cursor;) {
        mach_vm_address_t next = cursor;
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info = {0};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        kern_return_t kr = mach_vm_region(mach_task_self(), &next, &size, VM_REGION_BASIC_INFO_64,
                                         (vm_region_info_t)&info, &count, &object);
        if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
        if (kr == KERN_INVALID_ADDRESS) next = end;
        else if (kr != KERN_SUCCESS) break;
        if (next >= cursor && next - cursor >= bytes) {
            mach_vm_address_t address = cursor;
            if (mach_vm_allocate(mach_task_self(), &address, bytes, VM_FLAGS_FIXED) == KERN_SUCCESS)
                return address;
        }
        if (next >= end || size > end - next || next + size <= cursor) break;
        cursor = next + size;
    }
    return 0;
}

static inline mach_vm_address_t ready_module_data_near(mach_vm_address_t code,
                                                       mach_vm_size_t capacity,
                                                       mach_vm_size_t bytes)
{
    /* AArch64 ADRP has signed 21-bit page reach. Keep the whole module
     * group inside a span that also fits signed 32-bit PREL relocations. */
    const mach_vm_size_t radius = UINT64_C(0x3f000000);
    if (!code || !capacity || capacity >= radius || !bytes || bytes > radius ||
        UINT64_MAX - code < radius) return 0;
    mach_vm_address_t result = ready_module_gap(code + capacity, code + radius, bytes);
    if (!result && code > radius) result = ready_module_gap(code - radius, code, bytes);
    return result;
}
