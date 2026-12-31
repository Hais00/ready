/* SPDX-License-Identifier: MIT
 * Map discontiguous 4 KiB LKL pages into one macOS process address range.
 * mach_vm_remap aliases host pages; it does not create a VM or translate code.
 */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

struct host_vmap {
    const void *returned;
    mach_vm_address_t base;
    mach_vm_size_t bytes;
    struct host_vmap *next;
};

static pthread_mutex_t map_lock = PTHREAD_MUTEX_INITIALIZER;
static struct host_vmap *maps;

void *lkl_host_vmap_pages(const void *const *pages, unsigned int count,
                          unsigned long linux_page)
{
    const size_t host_page = (size_t)sysconf(_SC_PAGESIZE);
    if (!pages || !count || !linux_page || !host_page ||
        (host_page & (host_page - 1)) || host_page % linux_page ||
        count > (SIZE_MAX - host_page) / linux_page)
        return NULL;
    const size_t offset = (uintptr_t)pages[0] & (host_page - 1);
    const size_t span = offset + (size_t)count * linux_page;
    const size_t bytes = (span + host_page - 1) & ~(host_page - 1);
    const size_t blocks = bytes / host_page;
    uintptr_t *sources = calloc(blocks, sizeof(*sources));
    if (!sources) return NULL;
    for (unsigned int i = 0; i < count; ++i) {
        const size_t target = offset + (size_t)i * linux_page;
        const size_t block = target / host_page;
        const size_t within = target & (host_page - 1);
        const uintptr_t source = (uintptr_t)pages[i];
        if (!source || source < within ||
            ((source - within) & (host_page - 1)) ||
            (sources[block] && sources[block] != source - within)) {
            fprintf(stderr, "HOST_VMAP_UNREPRESENTABLE index=%u count=%u\n", i, count);
            free(sources);
            return NULL;
        }
        sources[block] = source - within;
    }
    for (size_t i = 0; i < blocks; ++i) if (!sources[i]) {
        free(sources);
        return NULL;
    }
    mach_vm_address_t base = 0;
    kern_return_t kr = mach_vm_allocate(mach_task_self(), &base, bytes,
                                        VM_FLAGS_ANYWHERE);
    if (kr != KERN_SUCCESS) {
        free(sources);
        return NULL;
    }
    for (size_t i = 0; i < blocks; ++i) {
        mach_vm_address_t target = base + i * host_page;
        vm_prot_t current = 0, maximum = 0;
        kr = mach_vm_remap(mach_task_self(), &target, host_page, 0,
                           VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                           sources[i], FALSE, &current, &maximum, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS || target != base + i * host_page) {
            fprintf(stderr, "HOST_VMAP_REMAP_FAILED block=%zu kr=0x%x\n", i, kr);
            mach_vm_deallocate(mach_task_self(), base, bytes);
            free(sources);
            return NULL;
        }
    }
    free(sources);
    struct host_vmap *record = malloc(sizeof(*record));
    if (!record) {
        mach_vm_deallocate(mach_task_self(), base, bytes);
        return NULL;
    }
    record->returned = (const void *)(uintptr_t)(base + offset);
    record->base = base;
    record->bytes = bytes;
    pthread_mutex_lock(&map_lock);
    record->next = maps;
    maps = record;
    pthread_mutex_unlock(&map_lock);
    fprintf(stderr, "HOST_VMAP_OK address=%p pages=%u host_blocks=%zu\n",
            record->returned, count, blocks);
    return (void *)record->returned;
}

void lkl_host_vunmap_pages(const void *address)
{
    pthread_mutex_lock(&map_lock);
    struct host_vmap **link = &maps;
    while (*link && (*link)->returned != address) link = &(*link)->next;
    struct host_vmap *record = *link;
    if (record) *link = record->next;
    pthread_mutex_unlock(&map_lock);
    if (!record) return;
    kern_return_t kr = mach_vm_deallocate(mach_task_self(), record->base,
                                          record->bytes);
    fprintf(stderr, "HOST_VUNMAP address=%p kr=0x%x\n", address, kr);
    free(record);
}

void lkl_host_vmap_release_all(void)
{
    pthread_mutex_lock(&map_lock);
    struct host_vmap *current = maps;
    maps = NULL;
    pthread_mutex_unlock(&map_lock);
    while (current) {
        struct host_vmap *next = current->next;
        mach_vm_deallocate(mach_task_self(), current->base, current->bytes);
        fprintf(stderr, "HOST_VMAP_LEFTOVER address=%p\n", current->returned);
        free(current);
        current = next;
    }
}
