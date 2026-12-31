// SPDX-License-Identifier: GPL-3.0-only
// Tracks which 16 KiB pages of mapped shared memory the process has written.
#ifndef READY_NATIVE_TRACK_H
#define READY_NATIVE_TRACK_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RNTRegion RNTRegion;

// Once, from the injected library, before the game creates threads where possible.
// The kernel write interposers only work when this file is in an injected or
// linked library, and never for calls made by that library itself: those must
// use RNTPin.
bool RNTStart(void);
// base and length are page aligned. Nothing is watched until RNTWatch.
// NULL before RNTStart or when the range overlaps another region.
RNTRegion *RNTAttach(void *base, size_t length);
// No other call on this region may be running or follow.
void RNTDetach(RNTRegion *region);
// These bytes now matter. Their pages start as changed. Watches are counted:
// each needs an Unwatch of the same range.
void RNTWatch(RNTRegion *region, size_t offset, size_t length);
void RNTUnwatch(RNTRegion *region, size_t offset, size_t length);
// The GPU writes these bytes, where no store faults and no compare can be trusted:
// a CPU store that puts back the value last sent would not be seen. Their pages
// are never hot again while watched, and verify mode leaves the bytes out.
void RNTExternal(RNTRegion *region, size_t offset, size_t length);
// Memory both processes see, for copies of hot pages. Optional, set once.
void RNTArena(void *base, size_t length);

typedef struct { size_t offset, length; const void *from; } RNTRun; // from: NULL for the bytes in place, else inside the arena
// Reports every watched range changed since the previous call, and only those pages. All stores that happened before the call are included.
// ticket: grows with every call, names the GPU work that will read the reported bytes.
// A run stays inside the union of the watched ranges; it may cover several that
// touch or overlap. run is called with the region locked: no calls on it.
void RNTCollect(RNTRegion *region, uint64_t ticket, void (*run)(void *context, RNTRun run), void *context);
// GPU work up to this ticket is over: arena slots it read can be reused.
void RNTCompleted(uint64_t ticket);

// Around a write by the kernel or by another process into tracked memory.
void RNTPin(const void *address, size_t length);
void RNTUnpin(const void *address, size_t length);

// faults: taken. protects: pages write protected. pages: pages reported.
// hot: compares of hot pages. hotBytes: reported from the arena. lost: verify mode.
typedef struct { uint64_t faults, protects, collects, pages, hot, hotBytes, lost; } RNTStats;
RNTStats RNTReadStats(void);

#ifdef __cplusplus
}
#endif
#endif
