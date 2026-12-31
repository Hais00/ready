// SPDX-License-Identifier: GPL-3.0-only
// A CPU-only transport test, separate from the Vulkan decoder.
#include "ReadyLinuxResident.h"
#ifndef READY_LAB_NATIVE_CHILD
#include "ReadyResidentThunk.h"
#endif
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern void ready_call(struct ReadyLinuxMessage *);
#ifndef READY_LAB_NATIVE_CHILD
asm(".text\n.globl ready_call\nready_call:\n.byte 0x0f,0x3f\n.byte " READY_RESIDENT_ASM "\n");

static uint64_t guard(void *start, size_t count, unsigned operation, uint64_t value)
{
    struct ReadyLinuxMessage call = {sizeof(call), READY_LINUX_VULKAN, -1, 0x47415244};
    call.args[0] = (uintptr_t)start;
    call.args[1] = count;
    call.args[2] = operation;
    call.args[3] = value;
    ready_call(&call);
    if (call.status) _exit(80);
    return call.args[4];
}

static void *touch(void *address)
{
    ((volatile unsigned char *)address)[0] = 0xf1;
    return NULL;
}

static int mapping_checks(void)
{
    const unsigned block = READY_LINUX_SNAPSHOT_BYTES, size = 4 * block;
    const int rw = PROT_READ | PROT_WRITE, flags = MAP_PRIVATE | MAP_ANONYMOUS;
    unsigned char *view = mmap(NULL, size, rw, flags, -1, 0);
    if (view == MAP_FAILED) return 31;
    // Two full LKD mincore batches, with four host pages per 16 KiB.
    unsigned char resident[512 + 2] = {0x17, [513] = 0x38};
    if (mincore(view, size, resident + 1) || resident[0] != 0x17 || resident[513] != 0x38) return 50;
    if (guard(view + 1, block, READY_LINUX_GUARD_ARM, 1) ||
        guard(view, block - 1, READY_LINUX_GUARD_ARM, 1) ||
        guard((void *)UINTPTR_MAX, size, READY_LINUX_GUARD_ARM, 1) ||
        guard(view, size, READY_LINUX_GUARD_ARM, 0)) return 32;
    uint64_t ticket = guard(view, size, READY_LINUX_GUARD_ARM, UINT64_MAX);
    if (!ticket || guard(view, size, READY_LINUX_GUARD_CHECK, ticket) != 15) return 33;
    if (guard(view, size, READY_LINUX_GUARD_ARM, 1) ||
        guard(view, size, READY_LINUX_GUARD_CHECK, ticket + 1) ||
        guard(view, block, READY_LINUX_GUARD_CHECK, ticket)) return 34;
    ((volatile unsigned char *)view)[block + 7] = 0x53;
    if (guard(view, size, READY_LINUX_GUARD_CHECK, ticket) != 13 || view[block + 7] != 0x53) return 35;
    // Test a checked write in the original LKD thread as well as a CPU store.
    if (guard(view + 2 * block, 1, 100, 0x67) || view[2 * block] != 0x67 ||
        guard(view, size, READY_LINUX_GUARD_CHECK, ticket) != 9) return 36;
    if (mprotect(view + 3 * block, 4096, PROT_READ) ||
        guard(view, size, READY_LINUX_GUARD_CHECK, ticket) ||
        mprotect(view + 3 * block, 4096, rw) ||
        (guard(view, size, READY_LINUX_GUARD_CHECK, ticket) & 8)) return 37;
    guard(view, size, READY_LINUX_GUARD_RELEASE, ticket);
    if (guard(view, size, READY_LINUX_GUARD_CHECK, ticket)) return 38;
    ticket = guard(view, size, READY_LINUX_GUARD_ARM, 5);
    if (!ticket || guard(view, size, READY_LINUX_GUARD_CHECK, ticket) != 5) return 39;
    if (madvise(view, block, MADV_DONTNEED) ||
        (guard(view, size, READY_LINUX_GUARD_CHECK, ticket) & 1)) return 40;
    if (munmap(view, size) || guard(view, size, READY_LINUX_GUARD_CHECK, ticket)) return 41;
    if (!mincore(view, size, resident + 1) || errno != ENOMEM) return 51;
    view = mmap(NULL, block, rw, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (view == MAP_FAILED || guard(view, block, READY_LINUX_GUARD_ARM, 1) || munmap(view, block)) return 42;
    view = mmap(NULL, block, PROT_READ, flags, -1, 0);
    if (view == MAP_FAILED || guard(view, block, READY_LINUX_GUARD_ARM, 1) || munmap(view, block)) return 43;
    view = mmap(NULL, 64 * block, rw, flags, -1, 0);
    if (view == MAP_FAILED) return 44;
    ticket = guard(view, 64 * block, READY_LINUX_GUARD_ARM, UINT64_MAX);
    if (!ticket || guard(view, 64 * block, READY_LINUX_GUARD_CHECK, ticket) != UINT64_MAX) return 45;
    pthread_t threads[4];
    const unsigned offsets[] = {0, 4096, 32 * block, 64 * block - 1};
    for (unsigned i = 0; i < 4; ++i)
        if (pthread_create(threads + i, NULL, touch, view + offsets[i])) return 46;
    for (unsigned i = 0; i < 4; ++i)
        if (pthread_join(threads[i], NULL) || view[offsets[i]] != 0xf1) return 47;
    if (guard(view, 64 * block, READY_LINUX_GUARD_CHECK, ticket) !=
        ~(1ull | (1ull << 32) | (1ull << 63))) return 48;
    guard(view, 64 * block, READY_LINUX_GUARD_RELEASE, ticket);
    ((volatile unsigned char *)view)[block] = 0x61;
    if (guard(view, 64 * block, READY_LINUX_GUARD_CHECK, ticket) ||
        view[block] != 0x61 || munmap(view, 64 * block)) return 49;
    return 0;
}

#endif

static void *exercise(void *unused)
{
    (void)unused;
    struct ReadyLinuxMessage denied = {sizeof(denied), READY_LINUX_TRANSFER, 0};
    ready_call(&denied);
    if (denied.status >= 0) return (void *)1;
    const unsigned size = 131099;
    unsigned char *region = malloc(size);
    if (!region) return (void *)2;
    for (unsigned i = 0; i < size; i++) region[i] = (unsigned char)i;
    struct ReadyLinuxMessage call = {sizeof(call), READY_LINUX_VULKAN, -1, 0x52445931};
    call.args[0] = (uintptr_t)region;
    call.args[1] = (uintptr_t)"Ready child";
    call.args[2] = (uint32_t)getpid();
    ready_call(&call);
    if (call.status || call.args[3] != 0x52445932) return (void *)3;
    for (unsigned i = 0; i < size; i++)
        if (region[i] != (unsigned char)(i ^ 0x5a)) return (void *)4;
    free(region);
    return NULL;
}

#ifdef READY_LAB_NATIVE_CHILD
int ready_lab_exercise(void) { return (int)(uintptr_t)exercise(NULL); }
#else
int main(void)
{
    int status = mapping_checks();
    if (status) return status;
    for (int child = 0; child < 2; child++) {
        pid_t pid = fork();
        if (pid < 0) return 7;
        if (!pid) {
            int check = mapping_checks();
            if (check) _exit(check);
            pthread_t threads[4];
            for (int n = 0; n < 4; n++)
                if (pthread_create(threads + n, NULL, exercise, NULL)) _exit(8);
            for (int n = 0; n < 4; n++) {
                void *result = NULL;
                if (pthread_join(threads[n], &result)) _exit(9);
                if (result) _exit(10 + (int)(uintptr_t)result);
            }
            _exit(0);
        }
        int status = 0;
        if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return 15;
        if (WEXITSTATUS(status)) return WEXITSTATUS(status);
    }
    return 0;
}
#endif
