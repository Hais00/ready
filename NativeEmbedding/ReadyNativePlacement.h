// SPDX-License-Identifier: GPL-3.0-only
// Opt-in, game process half of the placement diagnostic (see Engine/NativeGames/src/placement.rs):
// which shared heaps and buffers exist, and how the CPU changes the large ones over time.
// Active only when the profile directory holds a file named `placement` at first use. The game's
// threads never wait for the sampler and no object lives longer because of it: pages are copied
// through the kernel, which fails instead of faulting if a mapping has gone meanwhile.
// Include from one translation unit only.
#ifndef READY_NATIVE_PLACEMENT_H
#define READY_NATIVE_PLACEMENT_H
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RNPL_LISTED (64u << 10)
#define RNPL_SAMPLED (1u << 20)
#define RNPL_PAGE (16u << 10)
#define RNPL_CHUNK (64u * RNPL_PAGE)
#define RNPL_AGES 8

@interface RNPlaceRecord : NSObject {
@public
    uint64_t handle, length;
    uintptr_t address;          // 0 when the game does not map the renderer's memory.
    _Atomic bool contents, dead;
    // The rest belongs to the sampling side.
    bool reported, seen;
    uint64_t *hashes, *changed; // Per page; 0 in `changed` means never since the first sample.
    uint64_t samples, changes;
}
@end
@implementation RNPlaceRecord
- (void)dealloc {
    free(hashes);
    free(changed);
}
@end

static int rnplFile = -1;
static pthread_mutex_t rnplLock = PTHREAD_MUTEX_INITIALIZER;   // records and pending text
static pthread_mutex_t rnplScan = PTHREAD_MUTEX_INITIALIZER;   // sampling state
static NSMutableArray<RNPlaceRecord *> *rnplRecords;
static NSMutableString *rnplPending;

static void RNPLFlush(void) {
    pthread_mutex_lock(&rnplLock);
    NSString *text = rnplPending;
    rnplPending = [NSMutableString new];
    pthread_mutex_unlock(&rnplLock);
    const char *bytes = text.UTF8String;
    for (size_t left = strlen(bytes); left && rnplFile >= 0;) {
        ssize_t n = write(rnplFile, bytes, left);
        if (n <= 0) break;
        bytes += n;
        left -= (size_t)n;
    }
}

static void RNPLAppend(NSString *line) {
    pthread_mutex_lock(&rnplLock);
    [rnplPending appendString:line];
    pthread_mutex_unlock(&rnplLock);
}

static uint64_t RNPLHash(const uint64_t *words, size_t count) {
    uint64_t lane[4] = {1, 2, 3, 4};
    size_t i = 0;
    for (; i + 4 <= count; i += 4)
        for (int k = 0; k < 4; ++k) lane[k] = (lane[k] ^ words[i + k]) * 0x100000001b3ull;
    for (; i < count; ++i) lane[0] = (lane[0] ^ words[i]) * 0x100000001b3ull;
    return lane[0] ^ (lane[1] << 1) ^ (lane[2] << 2) ^ (lane[3] << 3);
}

static void RNPLSample(RNPlaceRecord *r, uint8_t *scratch) {
    size_t pages = (r->length + RNPL_PAGE - 1) / RNPL_PAGE;
    if (!r->hashes) {
        r->hashes = calloc(pages, sizeof(uint64_t));
        r->changed = calloc(pages, sizeof(uint64_t));
        if (!r->hashes || !r->changed) return;
    }
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (uint64_t at = 0; at < r->length && !atomic_load(&r->dead); at += RNPL_CHUNK) {
        mach_vm_size_t want = MIN((uint64_t)RNPL_CHUNK, r->length - at), got = 0;
        if (mach_vm_read_overwrite(mach_task_self(), r->address + at, want, (mach_vm_address_t)scratch, &got) ||
            got != want)
            return;
        memset(scratch + want, 0, (-want) & (RNPL_PAGE - 1));
        for (uint64_t in = 0; in < want; in += RNPL_PAGE) {
            size_t page = (at + in) / RNPL_PAGE;
            uint64_t hash = RNPLHash((const uint64_t *)(scratch + in), RNPL_PAGE / 8);
            if (r->seen && hash != r->hashes[page]) {
                r->changed[page] = now;
                ++r->changes;
            }
            r->hashes[page] = hash;
        }
    }
    if (r->seen) ++r->samples;
    r->seen = true;
}

static void RNPLSummary(RNPlaceRecord *r, uint64_t now) {
    static const uint64_t limit[RNPL_AGES - 2] = {250, 500, 1000, 2000, 4000, 16000}; // ms
    uint64_t age[RNPL_AGES] = {0}, recent = 0;
    size_t pages = (r->length + RNPL_PAGE - 1) / RNPL_PAGE;
    for (size_t i = 0; i < pages; ++i) {
        if (!r->changed[i]) {
            ++age[RNPL_AGES - 1];
            continue;
        }
        uint64_t ms = now > r->changed[i] ? (now - r->changed[i]) / 1000000 : 0;
        int bin = 0;
        while (bin < RNPL_AGES - 2 && ms > limit[bin]) ++bin;
        ++age[bin];
        if (ms <= 2000) ++recent;
    }
    NSMutableString *line = [NSMutableString
        stringWithFormat:@"pages handle=%llu length=%llu pages=%zu samples=%llu changed=%llu recent=%llu age=",
                         r->handle, r->length, pages, r->samples, r->changes, recent];
    for (int i = 0; i < RNPL_AGES; ++i) [line appendFormat:i ? @",%llu" : @"%llu", age[i]];
    [line appendString:@"\n"];
    RNPLAppend(line);
    r->samples = r->changes = 0;
}

// One pass over the live records. `report` also writes what was gathered.
static void RNPLPass(uint8_t *scratch, BOOL report) {
    pthread_mutex_lock(&rnplLock);
    NSArray<RNPlaceRecord *> *records = [rnplRecords copy];
    pthread_mutex_unlock(&rnplLock);
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), bytes = 0, buffers = 0;
    NSMutableArray *gone = [NSMutableArray new];
    for (RNPlaceRecord *r in records) {
        BOOL dead = atomic_load(&r->dead);
        if (!r->reported && atomic_load(&r->contents)) {
            r->reported = true;
            RNPLAppend([NSString stringWithFormat:@"contents handle=%llu\n", r->handle]);
        }
        BOOL sampled = r->address && r->length > RNPL_SAMPLED;
        if (sampled && !dead && scratch) {
            RNPLSample(r, scratch);
            bytes += r->length;
            ++buffers;
        }
        if (sampled && (report || dead) && r->changed) RNPLSummary(r, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        if (dead) [gone addObject:r];
    }
    pthread_mutex_lock(&rnplLock);
    [rnplRecords removeObjectsInArray:gone];
    pthread_mutex_unlock(&rnplLock);
    if (report)
        RNPLAppend([NSString stringWithFormat:@"sampler buffers=%llu bytes=%llu pass_us=%llu\n", buffers, bytes,
                                              (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1000]);
}

static uint8_t *rnplScratch;

static void *RNPLThread(void *unused) {
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    for (uint64_t reported = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);;) {
        @autoreleasepool {
            uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            BOOL report = start - reported >= 2000000000ull;
            pthread_mutex_lock(&rnplScan);
            RNPLPass(rnplScratch, report);
            pthread_mutex_unlock(&rnplScan);
            if (report) {
                reported = start;
                RNPLFlush();
            }
            // Four samples a second, and never more than a quarter of one core.
            uint64_t took = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
            usleep((useconds_t)(MAX(250000000ull, 3 * took) / 1000));
        }
    }
    return NULL;
}

static void RNPLExit(void) {
    if (pthread_mutex_trylock(&rnplScan)) return;
    @autoreleasepool {
        RNPLPass(rnplScratch, YES);
        RNPLFlush();
    }
    pthread_mutex_unlock(&rnplScan);
}

static BOOL RNPLActive(void) {
    static BOOL active;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *path = getenv("READY_NATIVE_PROFILE_DIR");
        if (!path || *path != '/') return;
        int dir = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dir < 0) return;
        struct stat s;
        if (!fstat(dir, &s) && s.st_uid == geteuid() && !(s.st_mode & 077) &&
            !faccessat(dir, "placement", F_OK, 0)) {
            char name[64];
            snprintf(name, sizeof(name), "placement-%d.txt", getpid());
            rnplFile = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        }
        close(dir);
        if (rnplFile < 0) return;
        rnplRecords = [NSMutableArray new];
        rnplPending = [NSMutableString stringWithString:@"client version=1\n"];
        rnplScratch = valloc(RNPL_CHUNK);
        pthread_t thread;
        if (pthread_create(&thread, NULL, RNPLThread, NULL)) return;
        pthread_detach(thread);
        atexit(RNPLExit);
        active = YES;
    });
    return active;
}

static void RNPLHeap(uint64_t handle, uint64_t length, MTLResourceOptions options) {
    if (!RNPLActive() || length < RNPL_LISTED) return;
    if ((options & MTLResourceStorageModeMask) != MTLResourceStorageModeShared) return;
    RNPLAppend([NSString stringWithFormat:@"heap handle=%llu length=%llu options=%lu wc=%d\n", handle, length,
                                          (unsigned long)options,
                                          (options & MTLResourceCPUCacheModeMask) == MTLResourceCPUCacheModeWriteCombined]);
}

// Returns the record the buffer keeps, nil when it is not listed.
static RNPlaceRecord *RNPLBuffer(uint64_t handle, uint64_t length, uint64_t heap, MTLResourceOptions options,
                                 const void *mapping) {
    if (!RNPLActive() || !handle || length < RNPL_LISTED) return nil;
    if ((options & MTLResourceStorageModeMask) != MTLResourceStorageModeShared) return nil;
    RNPlaceRecord *r = [RNPlaceRecord new];
    r->handle = handle;
    r->length = length;
    r->address = (uintptr_t)mapping;
    RNPLAppend([NSString stringWithFormat:@"buffer handle=%llu length=%llu heap=%llu options=%lu wc=%d direct=%d\n",
                                          handle, length, heap, (unsigned long)options,
                                          (options & MTLResourceCPUCacheModeMask) == MTLResourceCPUCacheModeWriteCombined,
                                          mapping != NULL]);
    pthread_mutex_lock(&rnplLock);
    [rnplRecords addObject:r];
    pthread_mutex_unlock(&rnplLock);
    return r;
}
#endif
