/* SPDX-License-Identifier: MIT
 * Bounded, opt-in host residency for the in-process GPU stack.
 * The bridge and the Linux host operations have a single installed owner.
 */
#include "ready_driver_memory.h"
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/getsect.h>
#include <malloc/malloc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <lkl_host.h>

#define LOCK_BUDGET (64u << 20)
#define CONTROL_RESERVE (4u << 20)
/* Leave room for the primary ICD and kernel metadata when the loader
 * brings in large optional libraries before the ICD. */
#define DEPENDENCY_LIMIT (32u << 20)

struct pin {
    const void *owner;
    uintptr_t base;
    size_t bytes;
    bool image;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    struct lkl_host_operations *ops;
    struct lkl_sem *(*sem_alloc)(int);
    void (*sem_free)(struct lkl_sem *);
    struct lkl_mutex *(*mutex_alloc)(int);
    void (*mutex_free)(struct lkl_mutex *);
    size_t page, wired, images, kernel_limit;
    unsigned skipped, failed, count;
    struct pin pins[2048];
} memory;
static atomic_size_t kernel_usage;
static atomic_bool images_ready;

/* Small controls can share malloc pages. Own one Darwin lock per page,
 * regardless of how many semaphores, mutexes or IRQ records share it. */
static bool already_pinned(uintptr_t base)
{
    for (unsigned i = 0; i < memory.count; ++i)
        if (memory.pins[i].base == base) return true;
    return false;
}

static bool pin_range(const void *owner, uintptr_t base, size_t bytes, const char *role)
{
    if (memory.count == sizeof(memory.pins) / sizeof(memory.pins[0])) {
        ++memory.skipped;
        return false;
    }
    if (already_pinned(base)) {
        /* Permanent state can share a page with another global. Keep
         * separate references only for independently freed controls. */
        if (!owner || role) return true;
    } else {
        const size_t budget = LOCK_BUDGET - memory.kernel_limit;
        if (bytes > budget - memory.wired ||
            (role && bytes > budget - CONTROL_RESERVE - memory.images)) {
            ++memory.skipped;
            if (role) fprintf(stderr, "READY_DRIVER_MEMLOCK skip=%s bytes=%zu reason=budget\n", role, bytes);
            return false;
        }
        if (mlock((void *)base, bytes) != 0) {
            if (++memory.failed <= 4)
                fprintf(stderr, "READY_DRIVER_MEMLOCK failed=%s bytes=%zu errno=%d\n",
                        role ? role : "control", bytes, errno);
            return false;
        }
        memory.wired += bytes;
        if (role) {
            memory.images += bytes;
            fprintf(stderr, "READY_DRIVER_MEMLOCK locked=%s bytes=%zu\n", role, bytes);
        }
    }
    memory.pins[memory.count++] = (struct pin){owner, base, bytes, role != NULL};
    return true;
}

/* Images are page-disjoint mappings. Do not truncate a large image to an
 * arbitrary prefix when it would exceed the budget. */
bool ready_driver_pin_image(const void *address, size_t bytes, const char *role)
{
    if (!memory.ops || !address || !bytes) return false;
    const size_t mask = memory.page - 1;
    const uintptr_t start = (uintptr_t)address;
    if (bytes > UINTPTR_MAX - start || start + bytes > UINTPTR_MAX - mask) return false;
    const uintptr_t base = start & ~mask;
    const uintptr_t end = (start + bytes + mask) & ~mask;
    pthread_mutex_lock(&lock);
    bool pinned = pin_range(address, base, end - base, role);
    pthread_mutex_unlock(&lock);
    return pinned;
}

bool ready_driver_pin_dependency(const void *address, size_t bytes)
{
    if (!memory.ops || !address || !bytes) return false;
    /* ELF mappings already start and end on page boundaries. */
    pthread_mutex_lock(&lock);
    bool pinned = false;
    if (memory.images <= DEPENDENCY_LIMIT && bytes <= DEPENDENCY_LIMIT - memory.images) {
        pinned = pin_range(address, (uintptr_t)address, bytes, "icd-dependency");
    } else {
        ++memory.skipped;
        fprintf(stderr, "READY_DRIVER_MEMLOCK skip=icd-dependency bytes=%zu reason=reserve\n", bytes);
    }
    pthread_mutex_unlock(&lock);
    return pinned;
}

static void pin_storage(const void *owner, const void *address, size_t size)
{
    if (!memory.ops || !address || !size) return;
    const uintptr_t start = (uintptr_t)address;
    pthread_mutex_lock(&lock);
    for (uintptr_t page = start & ~(memory.page - 1); page < start + size; page += memory.page)
        pin_range(owner, page, memory.page, NULL);
    pthread_mutex_unlock(&lock);
}

void ready_driver_pin_control(const void *allocation)
{
    if (memory.ops && allocation) pin_storage(allocation, allocation, malloc_size(allocation));
}

void ready_driver_pin_static(const void *address, size_t bytes)
{
    pin_storage(NULL, address, bytes);
}

static void remove_pin(unsigned i)
{
    const struct pin pin = memory.pins[i];
    memory.pins[i] = memory.pins[--memory.count];
    if (already_pinned(pin.base)) return;
    if (munlock((void *)pin.base, pin.bytes) == 0) {
        memory.wired -= pin.bytes;
        if (pin.image) memory.images -= pin.bytes;
    } else {
        ++memory.failed;
        fprintf(stderr, "READY_DRIVER_MEMLOCK unlock_failed bytes=%zu errno=%d\n", pin.bytes, errno);
    }
}

bool ready_driver_unpin(const void *owner)
{
    if (!memory.ops || !owner) return false;
    pthread_mutex_lock(&lock);
    unsigned before = memory.count;
    for (unsigned i = memory.count; i > 0; --i)
        if (memory.pins[i - 1].owner == owner) remove_pin(i - 1);
    bool released = before != memory.count;
    pthread_mutex_unlock(&lock);
    return released;
}

static struct lkl_sem *pinned_sem_alloc(int count)
{
    struct lkl_sem *sem = memory.sem_alloc(count);
    ready_driver_pin_control(sem);
    return sem;
}

static void pinned_sem_free(struct lkl_sem *sem)
{
    ready_driver_unpin(sem);
    memory.sem_free(sem);
}

static struct lkl_mutex *pinned_mutex_alloc(int recursive)
{
    struct lkl_mutex *mutex = memory.mutex_alloc(recursive);
    ready_driver_pin_control(mutex);
    return mutex;
}

static void pinned_mutex_free(struct lkl_mutex *mutex)
{
    ready_driver_unpin(mutex);
    memory.mutex_free(mutex);
}

bool ready_driver_memory_start(struct lkl_host_operations *ops)
{
    const char *setting = getenv("READY_DRIVER_MEMLOCK");
    if (!setting || strcmp(setting, "1") || memory.ops) return false;
    memory.page = (size_t)getpagesize();
    memory.ops = ops;
    memory.sem_alloc = ops->sem_alloc;
    memory.sem_free = ops->sem_free;
    memory.mutex_alloc = ops->mutex_alloc;
    memory.mutex_free = ops->mutex_free;
    ops->sem_alloc = pinned_sem_alloc;
    ops->sem_free = pinned_sem_free;
    ops->mutex_alloc = pinned_mutex_alloc;
    ops->mutex_free = pinned_mutex_free;

    Dl_info here = {0};
    if (dladdr((void *)&ready_driver_memory_start, &here) && here.dli_fbase) {
        const struct mach_header_64 *header = here.dli_fbase;
        unsigned long bytes = 0;
        const void *base = getsegmentdata(header, "__TEXT", &bytes);
        /* Signed Mach-O text is already RX. Darwin can deny wiring it.
         * Request read-ahead in that case, preserving code protections. */
        if (base && bytes && !ready_driver_pin_image(base, bytes, "backend-text")) {
            int status = madvise((void *)base, bytes, MADV_WILLNEED);
            fprintf(stderr, "READY_DRIVER_MEMLOCK backend_text_readahead=%d\n", status);
        }
        base = getsegmentdata(header, "__DATA_CONST", &bytes);
        ready_driver_pin_image(base, bytes, "backend-const");
        base = getsectiondata(header, "__DATA", "__data", &bytes);
        ready_driver_pin_image(base, bytes, "backend-data");
        /* Includes LKL's CPU ownership and interrupt dispatch state. */
        base = getsectiondata(header, "__DATA", "__common", &bytes);
        ready_driver_pin_image(base, bytes, "backend-common");
    }
    return true;
}

/* Once at ICD load, after RW -> RX, check the page dispositions without
 * reading the image contents or scanning the whole guest RAM. */
void ready_driver_verify_images(void)
{
    if (!memory.ops) return;
    size_t checked = 0, wired = 0, paged_out = 0;
    int flags[512];
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < memory.count; ++i) {
        const struct pin *pin = &memory.pins[i];
        if (!pin->image) continue;
        size_t offset = 0;
        while (offset < pin->bytes) {
            mach_vm_size_t count = (pin->bytes - offset) / memory.page;
            if (count > sizeof(flags) / sizeof(flags[0])) count = sizeof(flags) / sizeof(flags[0]);
            kern_return_t result = mach_vm_page_range_query(mach_task_self(), pin->base + offset,
                count * memory.page, (mach_vm_address_t)flags, &count);
            if (result != KERN_SUCCESS || !count) break;
            for (size_t j = 0; j < count; ++j) {
                if (flags[j] & VM_PAGE_QUERY_PAGE_WIRED) wired += memory.page;
                if (flags[j] & VM_PAGE_QUERY_PAGE_PAGED_OUT) paged_out += memory.page;
            }
            offset += count * memory.page;
        }
        checked += offset;
    }
    const size_t unknown = memory.images - checked;
    pthread_mutex_unlock(&lock);
    fprintf(stderr, "READY_DRIVER_MEMLOCK verify_image_bytes=%zu wired=%zu paged_out=%zu unknown=%zu\n",
            checked, wired, paged_out, unknown);
    atomic_store(&images_ready, true);
}

/* Divide the budget once. No contention with LKL allocation callbacks
 * during a scan or while wiring guest pages. */
size_t ready_driver_kernel_budget(void)
{
    if (!atomic_load(&images_ready)) return 0;
    pthread_mutex_lock(&lock);
    if (!memory.kernel_limit) {
        size_t used = memory.images + CONTROL_RESERVE;
        if (memory.wired > used) used = memory.wired;
        memory.kernel_limit = LOCK_BUDGET - used;
    }
    size_t limit = memory.kernel_limit;
    pthread_mutex_unlock(&lock);
    return limit;
}

void ready_driver_kernel_usage(size_t bytes)
{
    atomic_store(&kernel_usage, bytes);
}

void ready_driver_memory_report(void)
{
    if (!memory.ops) return;
    task_vm_info_data_t vm = {0};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    const kern_return_t result = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &count);
    pthread_mutex_lock(&lock);
    const size_t wired = memory.wired, images = memory.images;
    const unsigned skipped = memory.skipped, failed = memory.failed;
    pthread_mutex_unlock(&lock);
    const size_t kernel = atomic_load(&kernel_usage);
    fprintf(stderr, "READY_DRIVER_MEMLOCK uptime_us=%llu budget_bytes=%u locked_bytes=%zu image_bytes=%zu "
            "control_bytes=%zu lkl_bytes=%zu skipped=%u failures=%u "
            "process_compressed_bytes=%lld process_decompressions=%d\n",
            (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000),
            LOCK_BUDGET, wired + kernel, images, wired - images, kernel, skipped, failed,
            result == KERN_SUCCESS ? (long long)vm.compressed : -1LL,
            result == KERN_SUCCESS && count >= TASK_VM_INFO_REV5_COUNT ? vm.decompressions : -1);
}

void ready_driver_memory_stop(void)
{
    if (!memory.ops) return;
    atomic_store(&images_ready, false);
    memory.ops->sem_alloc = memory.sem_alloc;
    memory.ops->sem_free = memory.sem_free;
    memory.ops->mutex_alloc = memory.mutex_alloc;
    memory.ops->mutex_free = memory.mutex_free;
    while (memory.count) remove_pin(memory.count - 1);
    fprintf(stderr, "READY_DRIVER_MEMLOCK stopped remaining_bytes=%zu\n",
            memory.wired + atomic_exchange(&kernel_usage, 0));
    memset(&memory, 0, sizeof(memory));
}
