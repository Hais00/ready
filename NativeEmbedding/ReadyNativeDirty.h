// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_NATIVE_DIRTY_H
#define READY_NATIVE_DIRTY_H

#include <dispatch/dispatch.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    RNVDirtyPageBytes = 4096,
    RNVDirtyParallelThreshold = 4u << 20,
    RNVDirtyShards = 3,
};

static inline size_t RNVDirtyPageCount(size_t length) {
    return length / RNVDirtyPageBytes + (length % RNVDirtyPageBytes != 0);
}

typedef struct {
    const uint8_t *current;
    const uint8_t *shadow;
    uint8_t *pages;
    size_t length;
    size_t pageCount;
    size_t pagesPerShard;
} RNVDirtyComparison;

static inline void RNVDirtyCompareShard(void *context, size_t shard) {
    const RNVDirtyComparison *comparison = context;
    size_t first = shard * comparison->pagesPerShard;
    size_t limit = first + comparison->pagesPerShard;
    if (limit > comparison->pageCount) limit = comparison->pageCount;
    for (size_t page = first; page < limit; ++page) {
        size_t offset = page * RNVDirtyPageBytes;
        size_t remaining = comparison->length - offset;
        size_t size = remaining < RNVDirtyPageBytes ? remaining : RNVDirtyPageBytes;
        comparison->pages[page] = memcmp(comparison->current + offset, comparison->shadow + offset, size) != 0;
    }
}

// Both input ranges remain valid for the duration of this synchronous comparison.
// The caller supplies one output byte for each 4 KiB page, including a partial tail.
static inline void RNVDirtyComparePages(const uint8_t *current, const uint8_t *shadow, size_t length, uint8_t *pages) {
    RNVDirtyComparison comparison = {
        .current = current,
        .shadow = shadow,
        .pages = pages,
        .length = length,
        .pageCount = RNVDirtyPageCount(length),
    };
    if (length < RNVDirtyParallelThreshold) {
        comparison.pagesPerShard = comparison.pageCount;
        RNVDirtyCompareShard(&comparison, 0);
        return;
    }
    comparison.pagesPerShard = (comparison.pageCount + RNVDirtyShards - 1) / RNVDirtyShards;
    dispatch_apply_f(RNVDirtyShards, DISPATCH_APPLY_AUTO, &comparison, RNVDirtyCompareShard);
}

#endif
