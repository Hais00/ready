// SPDX-License-Identifier: GPL-3.0-only
// Offscreen. Two automatic heaps with many members, declared in every encoder
// by several recording threads while one thread creates, exports, releases and
// reuses members. Checks what the GPU reads and times useHeap and binding.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"
#include <stdatomic.h>
#include <pthread.h>

enum { Threads = 9, Encoders = 24, Bound = 48, Depth = 2, Permanent = 1024, Images = 64, Words = 64,
       Samples = 1 << 22 };
static const uint32_t PrivateWord = 0x5a5a5a5a;
static void require(BOOL ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "Pins test failed at %s\n", what);
        exit(1);
    }
}

// What the GPU reads at one moment: tables of exported addresses and IDs.
@interface Snapshot : NSObject
@property(strong) id<MTLBuffer> members, images;
@property(strong) NSData *expected; // uint32 per member, then per image
@property NSUInteger memberCount, imageCount;
@end
@implementation Snapshot
@end

@interface Slot : NSObject
@property(strong) id<MTLBuffer> buffer;
@property(strong) id<MTLTexture> texture;
@property uint32_t word;
@end
@implementation Slot
@end

static double pace; // seconds a recorder rests after a commit
static id<MTLDevice> device;
static id<MTLCommandQueue> queues[2];
static id<MTLComputePipelineState> pipeline;
static id<MTLHeap> privateHeap, sharedHeap;
static NSMutableArray<Slot *> *privateSlots, *sharedSlots, *imageSlots;
static NSArray<id<MTLBuffer>> *permanent;
static NSLock *publishing;
static Snapshot *published;
static _Atomic bool stopping;
static _Atomic uint64_t wrong, failed, commands, refused, created, retired, rounds;
static uint64_t wallTotal, cpuTotal;
static uint32_t *useTimes, *bindTimes;
static _Atomic size_t useCount, bindCount;

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static uint64_t cpuNow(void) { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }
static void sample(uint32_t *times, _Atomic size_t *count, uint64_t ns) {
    const size_t i = atomic_fetch_add_explicit(count, 1, memory_order_relaxed);
    if (i < Samples) times[i] = (uint32_t)MIN(ns, UINT32_MAX);
}
static MTLTextureDescriptor *imageDescriptor(MTLStorageMode storage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                                                width:4 height:4 mipmapped:NO];
    d.storageMode = storage;
    d.usage = MTLTextureUsageShaderRead;
    return d;
}

static Slot *sharedMember(uint32_t word) {
    id<MTLBuffer> buffer = [sharedHeap newBufferWithLength:Words * 4 options:MTLResourceStorageModeShared];
    if (!buffer) return nil;
    uint32_t *words = buffer.contents;
    require(words && buffer.gpuAddress, "shared member");
    for (unsigned i = 0; i < Words; ++i) words[i] = word;
    Slot *slot = [Slot new];
    slot.buffer = buffer;
    slot.word = word;
    return slot;
}
static Slot *sharedImage(uint32_t word) {
    id<MTLTexture> texture = [sharedHeap newTextureWithDescriptor:imageDescriptor(MTLStorageModeShared)];
    if (!texture) return nil;
    uint32_t texels[16];
    for (unsigned i = 0; i < 16; ++i) texels[i] = word;
    [texture replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:texels bytesPerRow:16];
    require(texture.gpuResourceID._impl, "shared image");
    Slot *slot = [Slot new];
    slot.texture = texture;
    slot.word = word;
    return slot;
}

// Private members hold one word everywhere: whatever takes their bytes and is
// filled again reads the same. Filled and completed before anyone names them.
static NSArray<Slot *> *privateMembers(NSUInteger count, id<MTLBuffer> pattern) {
    NSMutableArray<Slot *> *made = [NSMutableArray new];
    id<MTLCommandBuffer> cb = [queues[0] commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    for (NSUInteger i = 0; i < count; ++i) {
        id<MTLBuffer> buffer = [privateHeap newBufferWithLength:Words * 4 options:MTLResourceStorageModePrivate];
        if (!buffer) {
            atomic_fetch_add(&refused, 1);
            continue;
        }
        require(buffer.gpuAddress != 0, "private address");
        [blit copyFromBuffer:pattern sourceOffset:0 toBuffer:buffer destinationOffset:0 size:Words * 4];
        Slot *slot = [Slot new];
        slot.buffer = buffer;
        slot.word = PrivateWord;
        [made addObject:slot];
    }
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    require(cb.status == MTLCommandBufferStatusCompleted, "private fill");
    return made;
}

static void publish(void) {
    Snapshot *s = [Snapshot new];
    s.memberCount = privateSlots.count + sharedSlots.count;
    s.imageCount = imageSlots.count;
    s.members = [device newBufferWithLength:MAX((NSUInteger)1, s.memberCount) * 8 options:MTLResourceStorageModeShared];
    s.images = [device newBufferWithLength:MAX((NSUInteger)1, s.imageCount) * 8 options:MTLResourceStorageModeShared];
    NSMutableData *expected = [NSMutableData dataWithLength:(s.memberCount + s.imageCount) * 4];
    uint64_t *addresses = s.members.contents;
    MTLResourceID *ids = s.images.contents;
    uint32_t *words = expected.mutableBytes;
    NSUInteger n = 0;
    for (NSArray<Slot *> *list in @[privateSlots, sharedSlots])
        for (Slot *slot in list) {
            addresses[n] = slot.buffer.gpuAddress;
            require(addresses[n] != 0, "exported address");
            words[n++] = slot.word;
        }
    NSUInteger k = 0;
    for (Slot *slot in imageSlots) {
        ids[k++] = slot.texture.gpuResourceID;
        words[n++] = slot.word;
    }
    s.expected = expected;
    [publishing lock];
    published = s;
    [publishing unlock];
}

// Retires members after they have left the published tables, then lets new
// ones take their bytes. Half are released, half made aliasable first.
static void churn(id<MTLBuffer> pattern) {
    uint32_t next = 1000000;
    NSMutableArray<Slot *> *aliasable = [NSMutableArray new];
    unsigned seed = 7;
    while (!atomic_load(&stopping)) @autoreleasepool {
        const NSUInteger batch = 32;
        NSMutableArray<Slot *> *leaving = [NSMutableArray new];
        NSUInteger fromPrivate = 0, fromShared = 0, fromImages = 0;
        for (NSUInteger i = 0; i < batch && privateSlots.count && sharedSlots.count; ++i) {
            NSMutableArray<Slot *> *list = i & 1 ? sharedSlots : privateSlots;
            const NSUInteger at = rand_r(&seed) % list.count;
            [leaving addObject:list[at]];
            list[at] = list.lastObject;
            [list removeLastObject];
            if (i & 1) fromShared++;
            else fromPrivate++;
        }
        for (NSUInteger i = 0; i < 2 && imageSlots.count; ++i, ++fromImages) {
            const NSUInteger at = rand_r(&seed) % imageSlots.count;
            [leaving addObject:imageSlots[at]];
            imageSlots[at] = imageSlots.lastObject;
            [imageSlots removeLastObject];
        }
        publish();
        for (NSUInteger i = 0; i < leaving.count; ++i)
            if (i % 4 < 2) {
                [(id<MTLResource>)(leaving[i].buffer ?: (id)leaving[i].texture) makeAliasable];
                [aliasable addObject:leaving[i]];
            }
        atomic_fetch_add(&retired, leaving.count);
        [leaving removeAllObjects];
        // Aliasable objects go a few rounds later.
        while (aliasable.count > 4 * batch) [aliasable removeObjectAtIndex:0];
        NSArray<Slot *> *fresh = privateMembers(fromPrivate, pattern);
        [privateSlots addObjectsFromArray:fresh];
        NSUInteger made = fresh.count;
        for (NSUInteger i = 0; i < fromShared; ++i) {
            Slot *slot = sharedMember(next++);
            if (!slot) {
                atomic_fetch_add(&refused, 1);
                continue;
            }
            [sharedSlots addObject:slot];
            made++;
        }
        for (NSUInteger i = 0; i < fromImages; ++i) {
            Slot *slot = sharedImage(next++);
            if (!slot) {
                atomic_fetch_add(&refused, 1);
                continue;
            }
            [imageSlots addObject:slot];
            made++;
        }
        atomic_fetch_add(&created, made);
        atomic_fetch_add(&rounds, 1);
        publish();
        usleep(2000);
    }
}

static void verify(id<MTLCommandBuffer> cb, Snapshot *s, id<MTLBuffer> out) {
    [cb waitUntilCompleted];
    atomic_fetch_add(&commands, 1);
    if (cb.status != MTLCommandBufferStatusCompleted) {
        if (!atomic_fetch_add(&failed, 1)) NSLog(@"Pins command failed: %@", cb.error);
        return;
    }
    const uint32_t *want = s.expected.bytes, *got = out.contents;
    const NSUInteger n = s.memberCount + s.imageCount;
    for (NSUInteger i = 0; i < n; ++i)
        if (got[i] != want[i] && !atomic_fetch_add(&wrong, 1))
            NSLog(@"Pins wrong value at %lu of %lu/%lu: %u, expected %u", (unsigned long)i,
                  (unsigned long)s.memberCount, (unsigned long)s.imageCount, got[i], want[i]);
    if (got[n] != PrivateWord + 1) atomic_fetch_add(&wrong, 1);
}

static void *record(void *argument) {
    const unsigned thread = (unsigned)(uintptr_t)argument;
    id<MTLCommandQueue> queue = queues[thread & 1];
    id<MTLCommandBuffer> flight[Depth] = {nil};
    Snapshot *read[Depth] = {nil};
    id<MTLBuffer> out[Depth];
    for (unsigned i = 0; i < Depth; ++i)
        out[i] = [device newBufferWithLength:80000 * 4 options:MTLResourceStorageModeShared];
    uint64_t wall = 0, cpu = 0;
    for (unsigned turn = 0; !atomic_load(&stopping); ++turn) @autoreleasepool {
        const unsigned slot = turn % Depth;
        if (flight[slot]) verify(flight[slot], read[slot], out[slot]);
        const uint64_t began = now(), used = cpuNow();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        Snapshot *s = nil;
        for (unsigned encoder = 0; encoder < Encoders; ++encoder) {
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:pipeline];
            for (unsigned h = 0; h < 2; ++h) {
                id<MTLHeap> heap = h ? sharedHeap : privateHeap;
                const uint64_t t = now();
                [e useHeap:heap];
                sample(useTimes, &useCount, now() - t);
            }
            const NSUInteger first = (thread * 131 + turn * 17 + encoder * Bound) % (permanent.count - Bound);
            for (unsigned i = 0; i < Bound; ++i) {
                id<MTLBuffer> buffer = permanent[first + i];
                const uint64_t t = now();
                [e setBuffer:buffer offset:0 atIndex:4];
                sample(bindTimes, &bindCount, now() - t);
            }
            if (encoder == Encoders - 1) {
                // Taken after the declarations: all it names was alive then.
                [publishing lock];
                s = published;
                [publishing unlock];
                const uint32_t count[2] = {(uint32_t)s.memberCount, (uint32_t)s.imageCount};
                [e setBuffer:s.members offset:0 atIndex:0];
                [e setBuffer:s.images offset:0 atIndex:1];
                [e setBuffer:out[slot] offset:0 atIndex:2];
                [e setBytes:count length:sizeof count atIndex:3];
                [e dispatchThreads:MTLSizeMake(count[0] + count[1], 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            }
            [e endEncoding];
        }
        [cb commit];
        wall += now() - began;
        cpu += cpuNow() - used;
        flight[slot] = cb;
        read[slot] = s;
        if (pace > 0) usleep((useconds_t)(pace * 1e6));
    }
    for (unsigned i = 0; i < Depth; ++i)
        if (flight[i]) verify(flight[i], read[i], out[i]);
    @synchronized(publishing) {
        wallTotal += wall;
        cpuTotal += cpu;
    }
    return NULL;
}

static int order(const void *a, const void *b) {
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}
static void percentiles(const char *what, uint32_t *times, size_t count) {
    count = MIN(count, (size_t)Samples);
    require(count != 0, what);
    qsort(times, count, sizeof *times, order);
    printf("  %s p50 %u ns, p99 %u ns (%zu samples)\n", what, times[count / 2], times[count * 99 / 100], count);
}

static void run(NSUInteger members, double seconds) {
    MTLSizeAndAlign fit = [device heapBufferSizeAndAlignWithLength:Words * 4 options:MTLResourceStorageModePrivate],
                    shared = [device heapBufferSizeAndAlignWithLength:Words * 4 options:MTLResourceStorageModeShared],
                    image = [device heapTextureSizeAndAlignWithDescriptor:imageDescriptor(MTLStorageModeShared)];
    require(fit.size && shared.size && image.size, "member layout");
    MTLHeapDescriptor *d = [MTLHeapDescriptor new];
    d.type = MTLHeapTypeAutomatic;
    d.storageMode = MTLStorageModePrivate;
    d.size = (members + Permanent / 2 + members / 4) * MAX(fit.size, fit.align);
    privateHeap = [device newHeapWithDescriptor:d];
    d.storageMode = MTLStorageModeShared;
    d.size = (members + Permanent / 2 + members / 4) * MAX(shared.size, shared.align) +
             2 * Images * MAX(image.size, image.align);
    sharedHeap = [device newHeapWithDescriptor:d];
    require(privateHeap && sharedHeap, "heaps");
    id<MTLBuffer> pattern = [device newBufferWithLength:Words * 4 options:MTLResourceStorageModeShared];
    for (unsigned i = 0; i < Words; ++i) ((uint32_t *)pattern.contents)[i] = PrivateWord;
    NSMutableArray<id<MTLBuffer>> *kept = [NSMutableArray new];
    for (Slot *slot in privateMembers(Permanent / 2, pattern)) [kept addObject:slot.buffer];
    for (unsigned i = 0; i < Permanent / 2; ++i) {
        Slot *slot = sharedMember(PrivateWord + 1);
        require(slot != nil, "permanent member");
        [kept addObject:slot.buffer];
    }
    // The word a kernel reads from a bound member: the same in every one. The
    // shared ones hold it already.
    id<MTLBuffer> word = [device newBufferWithLength:4 options:MTLResourceStorageModeShared];
    *(uint32_t *)word.contents = PrivateWord + 1;
    id<MTLCommandBuffer> cb = [queues[0] commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    for (NSUInteger i = 0; i < Permanent / 2; ++i)
        [blit copyFromBuffer:word sourceOffset:0 toBuffer:kept[i] destinationOffset:0 size:4];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    require(cb.status == MTLCommandBufferStatusCompleted, "permanent fill");
    permanent = kept;
    privateSlots = [privateMembers(members - Permanent / 2, pattern) mutableCopy];
    sharedSlots = [NSMutableArray new];
    for (NSUInteger i = 0; i < members - Permanent / 2; ++i) {
        Slot *slot = sharedMember((uint32_t)i + 1);
        require(slot != nil, "shared members");
        [sharedSlots addObject:slot];
    }
    imageSlots = [NSMutableArray new];
    for (unsigned i = 0; i < Images; ++i) {
        Slot *slot = sharedImage(500000 + i);
        require(slot != nil, "shared images");
        [imageSlots addObject:slot];
    }
    publish();
    atomic_store(&stopping, false);
    atomic_store(&useCount, 0);
    atomic_store(&bindCount, 0);
    wallTotal = cpuTotal = 0;
    wrong = failed = commands = refused = created = retired = rounds = 0;
    pthread_t threads[Threads];
    for (unsigned i = 0; i < Threads; ++i) pthread_create(&threads[i], NULL, record, (void *)(uintptr_t)i);
    dispatch_group_t churned = dispatch_group_create();
    dispatch_group_async(churned, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ churn(pattern); });
    [NSThread sleepForTimeInterval:seconds];
    atomic_store(&stopping, true);
    for (unsigned i = 0; i < Threads; ++i) pthread_join(threads[i], NULL);
    dispatch_group_wait(churned, DISPATCH_TIME_FOREVER);
    printf("%lu members a heap, %.0f s: %llu command buffers, %llu churn rounds, %llu created, %llu retired, "
           "%llu refused, %llu wrong values, %llu failed commands\n",
           (unsigned long)members, seconds, commands, rounds, created, retired, refused, wrong, failed);
    percentiles("useHeap", useTimes, atomic_load(&useCount));
    percentiles("bind   ", bindTimes, atomic_load(&bindCount));
    printf("  recording threads blocked %.1f %% of %.2f s recording\n",
           wallTotal > cpuTotal ? 100.0 * (wallTotal - cpuTotal) / wallTotal : 0, wallTotal / 1e9);
    require(!wrong && !failed, "what the GPU read");
    published = nil;
    permanent = nil;
    privateSlots = sharedSlots = imageSlots = nil;
    privateHeap = sharedHeap = nil;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setbuf(stdout, NULL);
        double seconds = 6;
        NSUInteger only = 0;
        BOOL ready = NO;
        for (int i = 1; i < argc; ++i) {
            if (!strcmp(argv[i], "--require-ready")) ready = YES;
            else if (i + 1 < argc && !strcmp(argv[i], "--seconds")) seconds = atof(argv[++i]);
            else if (i + 1 < argc && !strcmp(argv[i], "--pace-ms")) pace = atof(argv[++i]) / 1e3;
            else if (i + 1 < argc && !strcmp(argv[i], "--members")) only = strtoul(argv[++i], NULL, 10);
            else return 64;
        }
        if (!ready || !(getenv("READY_NATIVE_GPU_FD") || getenv("READY_NATIVE_LOCAL"))) return 64;
        require(RNMConnect(), "renderer channel");
        device = RNMHostedDevice();
        require(device != nil, "device");
        queues[0] = [device newCommandQueue];
        queues[1] = [device newCommandQueue];
        publishing = [NSLock new];
        useTimes = calloc(Samples, sizeof *useTimes);
        bindTimes = calloc(Samples, sizeof *bindTimes);
        NSString *dir = [@(argv[0]) stringByDeletingLastPathComponent];
        NSError *error = nil;
        id<MTLLibrary> library =
            [device newLibraryWithURL:[NSURL fileURLWithPath:[dir stringByAppendingPathComponent:@"Pins.metallib"]]
                                error:&error];
        require(library != nil, "library");
        pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"pins_read"]
                                                         error:&error];
        require(pipeline != nil, "pipeline");
        const NSUInteger sizes[] = {4000, 16000};
        for (unsigned i = 0; i < 2; ++i) @autoreleasepool {
            if (!only) run(sizes[i], seconds);
            else if (!i) run(only, seconds);
        }
        printf("Pins stress passed\n");
    }
    return 0;
}
