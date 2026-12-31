// SPDX-License-Identifier: GPL-3.0-only
// xcrun clang -O3 -Wall -Wextra -Werror Tests/MetalBench/dirty_vm.m -o "$scratch/dirty_vm" && "$scratch/dirty_vm"
#include "../../NativeEmbedding/ReadyNativeDirty.h"
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static void check(size_t length) {
    size_t vmPage = (size_t)getpagesize();
    size_t capacity = (length + vmPage - 1) / vmPage * vmPage;
    uint8_t *a = mmap(NULL, capacity + vmPage, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    uint8_t *b = mmap(NULL, capacity + vmPage, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(a != MAP_FAILED && b != MAP_FAILED);
    assert(mprotect(a + capacity, vmPage, PROT_NONE) == 0);
    assert(mprotect(b + capacity, vmPage, PROT_NONE) == 0);
    uint8_t *current = a + capacity - length;
    uint8_t *shadow = b + capacity - length;
    size_t count = RNVDirtyPageCount(length);
    uint8_t *pages = malloc(count + 1);
    assert(pages);
    memset(pages, 0xff, count + 1);
    for (size_t page = 0; page < count; ++page) {
        if (page % 7 != 0 && page + 1 != count) continue;
        size_t next = (page + 1) * RNVDirtyPageBytes;
        current[(next < length ? next : length) - 1] = 0xc3;
    }
    RNVDirtyComparePages(current, shadow, length, pages);
    for (size_t page = 0; page < count; ++page) assert(pages[page] == (page % 7 == 0 || page + 1 == count));
    assert(pages[count] == 0xff);
    memcpy(shadow, current, length);
    RNVDirtyComparePages(current, shadow, length, pages);
    for (size_t page = 0; page < count; ++page) assert(pages[page] == 0);
    free(pages);
    assert(munmap(a, capacity + vmPage) == 0);
    assert(munmap(b, capacity + vmPage) == 0);
}

static volatile uint8_t observed;

static void measure(size_t length) {
    size_t count = RNVDirtyPageCount(length);
    uint8_t *current = malloc(length);
    uint8_t *shadow = malloc(length);
    uint8_t *pages = malloc(count);
    assert(current && shadow && pages);
    memset(current, 0x5d, length);
    memset(shadow, 0x5d, length);
    for (size_t page = 0; page < count; page += 127) current[page * RNVDirtyPageBytes]++;
    RNVDirtyComparison serial = {current, shadow, pages, length, count, count};
    const int iterations = 50;
    double elapsed[2] = {0, 0};
    for (int i = 0; i < iterations; ++i) {
        for (int mode = i % 2, j = 0; j < 2; ++j, mode ^= 1) {
            uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (mode == 0) RNVDirtyCompareShard(&serial, 0);
            else RNVDirtyComparePages(current, shadow, length, pages);
            elapsed[mode] += (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start);
            observed = pages[i % count];
        }
    }
    printf("%3zu MiB  serial %.3f ms  parallel %.3f ms\n", length >> 20,
           elapsed[0] / iterations / 1e6, elapsed[1] / iterations / 1e6);
    free(pages);
    free(shadow);
    free(current);
}

int main(void) {
    check(0);
    check(1);
    check(RNVDirtyPageBytes);
    check(RNVDirtyPageBytes + 1);
    check(RNVDirtyParallelThreshold - 1);
    check(RNVDirtyParallelThreshold);
    check(RNVDirtyParallelThreshold + 1);
    puts("Exact dirty page comparison passed");
    for (size_t length = 4u << 20; length <= 128u << 20; length *= 2) measure(length);
    return 0;
}
