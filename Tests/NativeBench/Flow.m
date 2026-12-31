// SPDX-License-Identifier: GPL-3.0-only
// Synthetic, self-checking Metal workload for the Metal to Vulkan translator.
// Offscreen. No game, driver discovery, window or store session.
// With --apple the same code runs on the local Metal device as the reference.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <simd/simd.h>
#import <stdatomic.h>
#import <sys/resource.h>
#import <unistd.h>
#import "ReadyNativeMetal.h"
#import "ReadyNativeTrack.h"
#import "ReadyNativeTransport.h"

enum { InFlight = 3, WaitSeconds = 30, StallSeconds = 40 };

static const char *scenarioName = "setup";
static _Atomic uint64_t progressAt, checkNanos;
static _Atomic uint32_t progressFrame;
// The frame whose results are being checked on this thread, or -1.
static __thread int64_t checkingFrame = -1;

static uint64_t nowNanos(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void progress(void) { atomic_store(&progressAt, nowNanos()); }

__attribute__((noreturn, format(printf, 2, 3))) static void die(int code, const char *format, ...) {
    va_list args;
    va_start(args, format);
    fprintf(stderr, "FAIL scenario=%s frame=%lld: ", scenarioName,
            checkingFrame >= 0 ? checkingFrame : (int64_t)atomic_load(&progressFrame));
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    fflush(NULL);
    _exit(code);
}
#define fail(...) die(1, __VA_ARGS__)
#define need(ok, what) do { if (!(ok)) fail("could not %s", what); } while (0)
static void expect(uint64_t found, uint64_t expected, const char *what, uint64_t index) {
    if (found != expected)
        fail("%s[%llu]: expected 0x%llx, found 0x%llx", what, index, expected, found);
}

// Same function as flow_mix in Flow.metal.
static inline uint32_t mix32(uint32_t a, uint32_t b) {
    uint32_t x = a * 0x9E3779B1u + b;
    x ^= x >> 15;
    x *= 0x2C1B3C6Du;
    x ^= x >> 13;
    return x;
}

typedef struct {
    id<MTLDevice> device;
    id<MTLLibrary> library;
    BOOL external;
    uint32_t frames;   // 0: run for the time budget
    double pace;       // 0: unpaced
    uint32_t weight;
} Context;

// ---- small helpers ------------------------------------------------------
static id<MTLBuffer> makeBuffer(id<MTLDevice> d, NSUInteger length, MTLStorageMode mode) {
    id<MTLBuffer> b = [d newBufferWithLength:length
                                     options:mode == MTLStorageModeShared ? MTLResourceStorageModeShared
                                                                          : MTLResourceStorageModePrivate];
    if (!b) fail("could not create a %s buffer of %lu bytes", mode == MTLStorageModeShared ? "shared" : "private",
                 (unsigned long)length);
    return b;
}
static void *pointer(id<MTLBuffer> b) {
    void *p = b.contents;
    need(p != NULL, "map a shared buffer");
    return p;
}
static id<MTLComputePipelineState> compute(Context *x, NSString *name) {
    NSError *error = nil;
    id<MTLFunction> f = [x->library newFunctionWithName:name];
    if (!f) fail("missing function %s", name.UTF8String);
    id<MTLComputePipelineState> p = [x->device newComputePipelineStateWithFunction:f error:&error];
    if (!p) fail("compute pipeline %s: %s", name.UTF8String, error.localizedDescription.UTF8String ?: "no error");
    return p;
}
static id<MTLRenderPipelineState> render(Context *x, NSString *vertex, NSString *fragment, MTLPixelFormat color,
                                         MTLPixelFormat depth, BOOL additive) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [x->library newFunctionWithName:vertex];
    d.fragmentFunction = [x->library newFunctionWithName:fragment];
    need(d.vertexFunction && d.fragmentFunction, "find render functions");
    d.colorAttachments[0].pixelFormat = color;
    d.depthAttachmentPixelFormat = depth;
    if (additive) {
        MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[0];
        c.blendingEnabled = YES;
        c.sourceRGBBlendFactor = c.destinationRGBBlendFactor = MTLBlendFactorOne;
        c.sourceAlphaBlendFactor = c.destinationAlphaBlendFactor = MTLBlendFactorOne;
    }
    NSError *error = nil;
    id<MTLRenderPipelineState> p = [x->device newRenderPipelineStateWithDescriptor:d error:&error];
    if (!p) fail("render pipeline %s/%s: %s", vertex.UTF8String, fragment.UTF8String,
                 error.localizedDescription.UTF8String ?: "no error");
    return p;
}
static id<MTLTexture> makeTexture(id<MTLDevice> d, MTLPixelFormat format, NSUInteger w, NSUInteger h,
                                  MTLTextureUsage usage, MTLStorageMode storage) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h
                                                                             mipmapped:NO];
    t.usage = usage;
    t.storageMode = storage;
    id<MTLTexture> image = [d newTextureWithDescriptor:t];
    need(image != nil, "create a texture");
    return image;
}
static id<MTLRenderCommandEncoder> renderPass(id<MTLCommandBuffer> cb, id<MTLTexture> color, MTLLoadAction load) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = color;
    pass.colorAttachments[0].loadAction = load;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    need(e != nil, "start a render pass");
    return e;
}
static id<MTLCommandBuffer> newCommands(id<MTLCommandQueue> queue) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    need(cb != nil, "create a command buffer");
    return cb;
}
static void dispatch1(id<MTLComputeCommandEncoder> e, NSUInteger threads) {
    [e dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(MIN(threads, 64), 1, 1)];
}
static void waitValue(id<MTLSharedEvent> event, uint64_t value, const char *what) {
    if (![event waitUntilSignaledValue:value timeoutMS:WaitSeconds * 1000])
        die(2, "timeout waiting for %s: expected event value %llu, found %llu", what, value, event.signaledValue);
    progress();
}

// ---- frame pacing and accounting ----------------------------------------
@interface Frames : NSObject {
    dispatch_semaphore_t _slots;
    dispatch_queue_t _checks;
    NSMutableData *_done;
    uint64_t _start, _next;
    double _budget, _pace;
    uint32_t _limit, _begun;
    uint64_t _checkedBefore;
}
- (instancetype)initWith:(Context *)x budget:(double)seconds;
- (BOOL)more:(uint32_t *)frame;
- (dispatch_group_t)group;
- (void)end:(dispatch_group_t)group check:(void (^)(void))check;
- (void)drain;
- (void)report;
@end
@implementation Frames
- (instancetype)initWith:(Context *)x budget:(double)seconds {
    if ((self = [super init])) {
        _slots = dispatch_semaphore_create(InFlight);
        _checks = dispatch_queue_create("flow.checks", DISPATCH_QUEUE_SERIAL);
        _done = [NSMutableData data];
        _budget = seconds;
        _limit = x->frames;
        _pace = x->pace;
        _checkedBefore = atomic_load(&checkNanos);
        _start = _next = nowNanos();
    }
    return self;
}
// Blocks until a frame slot is free. Returns NO when the scenario is over.
- (BOOL)more:(uint32_t *)frame {
    if (_limit ? _begun >= _limit : _begun >= 8 && (nowNanos() - _start) / 1e9 >= _budget) return NO;
    if (_pace > 0) {
        uint64_t now = nowNanos();
        if (_next > now) usleep((useconds_t)((_next - now) / 1000));
        _next = MAX(_next, now) + (uint64_t)(1e9 / _pace);
    }
    if (dispatch_semaphore_wait(_slots, dispatch_time(DISPATCH_TIME_NOW, WaitSeconds * NSEC_PER_SEC)))
        die(2, "timeout: frame %u never completed", _begun - InFlight);
    *frame = _begun++;
    atomic_store(&progressFrame, *frame);
    progress();
    return YES;
}
- (dispatch_group_t)group {
    return dispatch_group_create();
}
static void track(dispatch_group_t group, id<MTLCommandBuffer> cb) {
    dispatch_group_enter(group);
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        if (done.status != MTLCommandBufferStatusCompleted)
            fail("command buffer %s: status %lu, %s", done.label.UTF8String ?: "?", (unsigned long)done.status,
                 done.error.localizedDescription.UTF8String ?: "no error");
        progress();
        dispatch_group_leave(group);
    }];
}
// check runs once every tracked handler of the frame has run.
- (void)end:(dispatch_group_t)group check:(void (^)(void))check {
    dispatch_semaphore_t slots = _slots;
    NSMutableData *done = _done;
    dispatch_group_notify(group, _checks, ^{
        uint64_t before = nowNanos();
        checkingFrame = (int64_t)(done.length / sizeof before); // Frames finish in order.
        check();
        checkingFrame = -1;
        uint64_t after = nowNanos();
        atomic_fetch_add(&checkNanos, after - before);
        [done appendBytes:&after length:sizeof after];
        progress();
        dispatch_semaphore_signal(slots);
    });
}
- (void)drain {
    for (unsigned i = 0; i < InFlight; ++i)
        if (dispatch_semaphore_wait(_slots, dispatch_time(DISPATCH_TIME_NOW, WaitSeconds * NSEC_PER_SEC)))
            die(2, "timeout while draining the last frames");
    for (unsigned i = 0; i < InFlight; ++i) dispatch_semaphore_signal(_slots);
}
static int compareDoubles(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}
- (void)report {
    __block NSData *done = nil;
    dispatch_sync(_checks, ^{ done = [self->_done copy]; });
    const uint64_t *at = done.bytes;
    size_t n = done.length / sizeof(*at);
    if (n != _begun) fail("frame count: expected %u completed, found %zu", _begun, n);
    need(n > 1, "measure at least two frames");
    double *ms = calloc(n - 1, sizeof(*ms));
    for (size_t i = 1; i < n; ++i) ms[i - 1] = (at[i] - at[i - 1]) / 1e6;
    qsort(ms, n - 1, sizeof(*ms), compareDoubles);
    double wall = (at[n - 1] - _start) / 1e9;
    printf("%-9s frames=%-5zu fps=%-8.1f median=%.2f ms p95=%.2f ms p99=%.2f ms time=%.1f s checks=%.1f%%\n",
           scenarioName, n, n / wall, ms[(n - 2) / 2], ms[(size_t)((n - 2) * .95)], ms[(size_t)((n - 2) * .99)], wall,
           100. * (atomic_load(&checkNanos) - _checkedBefore) / 1e9 / wall);
    free(ms);
}
@end

// Time spent verifying outside the completion path.
#define CHECKED(...) do { uint64_t c_ = nowNanos(); __VA_ARGS__; atomic_fetch_add(&checkNanos, nowNanos() - c_); } while (0)

// ---- 1. ring -------------------------------------------------------------
enum { Rings = 8, Edits = 18, ResultWords = 64 };
typedef enum { RingDirect, RingUseResource, RingUseHeap } RingBinding;
typedef enum { RingStandalone, RingAutomatic, RingPlacement } RingPlace;
typedef struct { uint32_t salt, words; } RingParam;
typedef struct {
    id<MTLBuffer> buffer, copy, output, table[InFlight], indices;
    id<MTLHeap> heap;
    uint32_t *mapped, *shadow[InFlight], *index, hash[InFlight];
    NSUInteger bytes;
    uint32_t words, salt;
    RingBinding binding;
} Ring;
static uint32_t ringValue(uint32_t v, uint32_t i, uint32_t salt) { return v * 2654435761u + i * 0x9E3779B1u + salt; }

static void ringScenario(Context *x) {
    static const struct { NSUInteger bytes; RingPlace place; RingBinding binding; } layout[Rings] = {
        {256, RingStandalone, RingDirect},
        {4096, RingAutomatic, RingUseHeap},
        {65536, RingPlacement, RingDirect},
        {1 << 20, RingStandalone, RingUseResource},
        {1 << 20, RingAutomatic, RingDirect},
        {8 << 20, RingPlacement, RingUseResource},
        // Three slots of one 128 MiB buffer.
        {((128u << 20) / InFlight) & ~255u, RingStandalone, RingDirect},
        {65536, RingPlacement, RingUseHeap},
    };
    id<MTLDevice> device = x->device;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    need(queue != nil, "create a queue");
    id<MTLComputePipelineState> direct = compute(x, @"flow_ring_direct"), address = compute(x, @"flow_ring_address"),
                                reduce = compute(x, @"flow_ring_reduce"), sample = compute(x, @"flow_ring_sample");
    static Ring rings[Rings];
    for (unsigned r = 0; r < Rings; ++r) {
        Ring *ring = &rings[r];
        NSUInteger slot = layout[r].bytes, total = slot * InFlight;
        ring->bytes = slot;
        ring->words = (uint32_t)(slot / 4);
        ring->salt = mix32(r, 0x5a17);
        ring->binding = layout[r].binding;
        if (layout[r].place == RingStandalone)
            ring->buffer = makeBuffer(device, total, MTLStorageModeShared);
        else {
            MTLSizeAndAlign fit = [device heapBufferSizeAndAlignWithLength:total options:MTLResourceStorageModeShared];
            need(fit.size >= total && fit.align, "size a shared heap buffer");
            MTLHeapDescriptor *d = [MTLHeapDescriptor new];
            d.storageMode = MTLStorageModeShared;
            d.type = layout[r].place == RingPlacement ? MTLHeapTypePlacement : MTLHeapTypeAutomatic;
            d.size = fit.size + (d.type == MTLHeapTypePlacement ? fit.align : 0);
            ring->heap = [device newHeapWithDescriptor:d];
            need(ring->heap != nil, "create a shared heap");
            ring->buffer = d.type == MTLHeapTypePlacement
                               ? [ring->heap newBufferWithLength:total options:MTLResourceStorageModeShared
                                                          offset:fit.align]
                               : [ring->heap newBufferWithLength:total options:MTLResourceStorageModeShared];
            need(ring->buffer != nil, "place a buffer in a shared heap");
        }
        ring->mapped = pointer(ring->buffer); // Once, for the whole life.
        if (ring->binding == RingDirect) ring->copy = makeBuffer(device, slot, MTLStorageModePrivate);
        ring->output = makeBuffer(device, slot, MTLStorageModePrivate);
        ring->indices = makeBuffer(device, InFlight * 256, MTLStorageModeShared);
        ring->index = pointer(ring->indices);
        for (unsigned s = 0; s < InFlight; ++s) {
            ring->shadow[s] = malloc(slot);
            need(ring->shadow[s] != NULL, "allocate the shadow");
            uint32_t h = 0;
            for (uint32_t i = 0; i < ring->words; ++i) {
                uint32_t v = mix32(r * 7 + s, i);
                ring->shadow[s][i] = v;
                h += mix32(i, ringValue(v, i, ring->salt));
            }
            ring->hash[s] = h;
            memcpy(ring->mapped + s * ring->words, ring->shadow[s], slot);
            if (ring->binding != RingDirect) {
                ring->table[s] = makeBuffer(device, 8, MTLStorageModeShared);
                uint64_t where = ring->buffer.gpuAddress + s * slot;
                need(ring->buffer.gpuAddress != 0, "get a buffer GPU address");
                memcpy(pointer(ring->table[s]), &where, sizeof where);
            }
        }
    }
    id<MTLBuffer> results[InFlight];
    uint32_t *result[InFlight];
    for (unsigned s = 0; s < InFlight; ++s) {
        results[s] = makeBuffer(device, Rings * ResultWords * 4, MTLStorageModeShared);
        result[s] = pointer(results[s]);
    }
    typedef struct { uint32_t hash, samples[Edits], at[Edits]; } Expected;
    static Expected expected[InFlight][Rings];
    Frames *frames = [[Frames alloc] initWith:x budget:4];
    uint32_t f;
    while ([frames more:&f]) @autoreleasepool {
        unsigned s = f % InFlight;
        dispatch_group_t group = [frames group];
        id<MTLCommandBuffer> cb = newCommands(queue);
        memset(result[s], 0, Rings * ResultWords * 4);
        for (unsigned r = 0; r < Rings; ++r) {
            Ring *ring = &rings[r];
            RingParam p = {ring->salt, ring->words};
            if (ring->binding == RingDirect) {
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit copyFromBuffer:ring->buffer sourceOffset:s * ring->bytes toBuffer:ring->copy
                   destinationOffset:0 size:ring->bytes];
                [blit endEncoding];
            }
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            if (ring->binding == RingDirect) {
                [e setComputePipelineState:direct];
                [e setBuffer:ring->copy offset:0 atIndex:0];
            } else {
                [e setComputePipelineState:address];
                [e setBuffer:ring->table[s] offset:0 atIndex:0];
                if (ring->binding == RingUseHeap) [e useHeap:ring->heap];
                else [e useResource:ring->buffer usage:MTLResourceUsageRead];
            }
            [e setBuffer:ring->output offset:0 atIndex:1];
            [e setBytes:&p length:sizeof p atIndex:2];
            dispatch1(e, ring->words);
            [e setComputePipelineState:reduce];
            [e setBuffer:ring->output offset:0 atIndex:0];
            [e setBuffer:results[s] offset:r * ResultWords * 4 atIndex:1];
            dispatch1(e, (ring->words + 63) / 64);
            [e setComputePipelineState:sample];
            [e setBuffer:ring->indices offset:s * 256 atIndex:2];
            dispatch1(e, Edits);
            [e endEncoding];
        }
        track(group, cb);
        // The CPU writes come last, through the old pointers. Nothing but
        // the commit follows them.
        for (unsigned r = 0; r < Rings; ++r) {
            Ring *ring = &rings[r];
            uint32_t *slot = ring->mapped + s * ring->words, *shadow = ring->shadow[s];
            Expected *want = &expected[s][r];
            for (unsigned k = 0; k < Edits; ++k) {
                uint32_t i = k == 0 ? 0 : k == 1 ? ring->words - 1 : mix32(f * 31 + r, k) % ring->words;
                uint32_t v = mix32(f + 1, r * 64 + k);
                ring->hash[s] += mix32(i, ringValue(v, i, ring->salt)) - mix32(i, ringValue(shadow[i], i, ring->salt));
                shadow[i] = slot[i] = v;
                ring->index[s * 64 + k] = i;
                want->at[k] = i;
            }
            for (unsigned k = 0; k < Edits; ++k) want->samples[k] = ringValue(shadow[want->at[k]], want->at[k], ring->salt);
            want->hash = ring->hash[s];
        }
        [cb commit];
        const uint32_t *got = result[s];
        [frames end:group check:^{
            for (unsigned r = 0; r < Rings; ++r) {
                const uint32_t *words = got + r * ResultWords;
                const Expected *want = &expected[s][r];
                for (unsigned k = 0; k < Edits; ++k)
                    if (words[1 + k] != want->samples[k])
                        fail("ring %u (%lu bytes per slot) edited word %u: expected 0x%08x, found 0x%08x", r,
                             (unsigned long)rings[r].bytes, want->at[k], want->samples[k], words[1 + k]);
                if (words[0] != want->hash)
                    fail("ring %u (%lu bytes per slot) whole-slot hash: expected 0x%08x, found 0x%08x", r,
                         (unsigned long)rings[r].bytes, want->hash, words[0]);
            }
        }];
    }
    [frames drain];
    [frames report];
    // The GPU never writes a ring: every mapped byte must still be the CPU's.
    for (unsigned r = 0; r < Rings; ++r) {
        for (unsigned s = 0; s < InFlight; ++s) {
            if (memcmp(rings[r].mapped + s * rings[r].words, rings[r].shadow[s], rings[r].bytes))
                fail("ring %u slot %u: mapped bytes differ from the CPU writes", r, s);
            free(rings[r].shadow[s]);
        }
        rings[r] = (Ring){0};
    }
}

// ---- 2. queues -----------------------------------------------------------
enum { Steps = 27, ChainWords = 32 };
typedef struct { uint32_t step, reset; } ChainStep;
static unsigned queueOf(unsigned k) { return (k + k / 3) % 3; } // 0 render, 1 compute, 2 blit

static void queuesScenario(Context *x) {
    id<MTLDevice> device = x->device;
    id<MTLCommandQueue> queues[3];
    for (unsigned q = 0; q < 3; ++q) need((queues[q] = [device newCommandQueue]) != nil, "create a queue");
    id<MTLComputePipelineState> chain = compute(x, @"flow_chain"), publish = compute(x, @"flow_chain_publish");
    id<MTLRenderPipelineState> draw =
        render(x, @"flow_full_vertex", @"flow_chain_fragment", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, NO);
    id<MTLTexture> pixel = makeTexture(device, MTLPixelFormatRGBA8Unorm, 1, 1, MTLTextureUsageRenderTarget,
                                       MTLStorageModePrivate);
    id<MTLBuffer> state = makeBuffer(device, ChainWords * 4, MTLStorageModePrivate),
                  witness = makeBuffer(device, Steps * 8, MTLStorageModePrivate),
                  zero = makeBuffer(device, 4, MTLStorageModeShared);
    memset(pointer(zero), 0, 4);
    id<MTLBuffer> results[InFlight], tokenA[InFlight], tokenB[InFlight];
    uint32_t *result[InFlight], *valueA[InFlight], *valueB[InFlight];
    for (unsigned s = 0; s < InFlight; ++s) {
        results[s] = makeBuffer(device, (32 + Steps * 2) * 4, MTLStorageModeShared);
        result[s] = pointer(results[s]);
        tokenA[s] = makeBuffer(device, 4, MTLStorageModeShared);
        valueA[s] = pointer(tokenA[s]);
        tokenB[s] = makeBuffer(device, 4, MTLStorageModeShared);
        valueB[s] = pointer(tokenB[s]);
    }
    uint32_t *const *tokenWords = valueB;
    id<MTLEvent> events[2] = {[device newEvent], [device newSharedEvent]};
    id<MTLSharedEvent> done = [device newSharedEvent], middle = [device newSharedEvent],
                       hostA = [device newSharedEvent], hostB = [device newSharedEvent];
    need(events[0] && events[1] && done && middle && hostA && hostB, "create events");
    dispatch_queue_t listening = dispatch_queue_create("flow.listener", DISPATCH_QUEUE_SERIAL);
    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:listening];
    static _Atomic uint64_t handled[3], heard;
    for (unsigned q = 0; q < 3; ++q) atomic_store(&handled[q], 0);
    atomic_store(&heard, 0);
    uint64_t committed[3] = {0};
    static const unsigned orders[6][3] = {{2, 1, 0}, {1, 2, 0}, {0, 1, 2}, {2, 0, 1}, {1, 0, 2}, {0, 2, 1}};

    // The CPU step between command buffers 17 and 18 of frame g.
    void (^release)(uint32_t) = ^(uint32_t g) {
        waitValue(middle, 2 * (uint64_t)g + 2, "the GPU to reach step 17");
        if (hostA.signaledValue < g + 1ull)
            fail("order: step 17 ran before the listener released step 9 (hostA %llu)", hostA.signaledValue);
        *tokenWords[g % InFlight] = (uint16_t)mix32(g, 18);
        hostB.signaledValue = g + 1ull;
    };
    Frames *frames = [[Frames alloc] initWith:x budget:3];
    uint32_t f, last = 0;
    while ([frames more:&f]) @autoreleasepool {
        unsigned s = f % InFlight;
        dispatch_group_t group = [frames group];
        uint64_t base = (uint64_t)f * 64;
        id<MTLCommandBuffer> commands[Steps];
        uint32_t *a = valueA[s];
        [middle notifyListener:listener atValue:2 * (uint64_t)f + 1 block:^(id<MTLSharedEvent> event, uint64_t value) {
            (void)event;
            if (value < 2 * (uint64_t)f + 1) fail("listener value: expected %u, found %llu", 2 * f + 1, value);
            *a = (uint16_t)mix32(f, 9);
            atomic_fetch_add(&heard, 1);
            hostA.signaledValue = f + 1ull;
        }];
        for (unsigned k = 0; k < Steps; ++k) {
            unsigned q = queueOf(k);
            id<MTLCommandBuffer> cb = newCommands(queues[q]);
            cb.label = [NSString stringWithFormat:@"step %u", k];
            if (k == 0) {
                if (f) [cb encodeWaitForEvent:done value:f];
            } else if (k == 9)
                [cb encodeWaitForEvent:hostA value:f + 1ull];
            else if (k == 18)
                [cb encodeWaitForEvent:hostB value:f + 1ull];
            else
                [cb encodeWaitForEvent:events[(k - 1) & 1] value:base + k];
            ChainStep p = {k, k == 0};
            id<MTLBuffer> token = k == 9 ? tokenA[s] : k == 18 ? tokenB[s] : zero;
            if (q == 0) {
                id<MTLRenderCommandEncoder> e = renderPass(cb, pixel, MTLLoadActionDontCare);
                [e setRenderPipelineState:draw];
                [e setFragmentBuffer:state offset:0 atIndex:0];
                [e setFragmentBytes:&p length:sizeof p atIndex:1];
                [e setFragmentBuffer:token offset:0 atIndex:2];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e endEncoding];
            } else if (q == 1) {
                id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                [e setComputePipelineState:chain];
                [e setBuffer:state offset:0 atIndex:0];
                [e setBytes:&p length:sizeof p atIndex:1];
                [e setBuffer:token offset:0 atIndex:2];
                dispatch1(e, 1);
                if (k == Steps - 1) {
                    [e memoryBarrierWithScope:MTLBarrierScopeBuffers];
                    [e setComputePipelineState:publish];
                    [e setBuffer:state offset:0 atIndex:0];
                    [e setBuffer:witness offset:0 atIndex:1];
                    [e setBuffer:results[s] offset:0 atIndex:2];
                    dispatch1(e, 32 + Steps * 2);
                }
                [e endEncoding];
            } else {
                id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
                [e copyFromBuffer:state sourceOffset:0 toBuffer:witness destinationOffset:k * 8 size:8];
                [e endEncoding];
            }
            [cb encodeSignalEvent:events[k & 1] value:base + k + 1];
            if (k == 8) [cb encodeSignalEvent:middle value:2 * (uint64_t)f + 1];
            if (k == 17) [cb encodeSignalEvent:middle value:2 * (uint64_t)f + 2];
            if (k == Steps - 1) [cb encodeSignalEvent:done value:f + 1ull];
            track(group, cb);
            commands[k] = cb;
        }
        // Whole queues at a time: most waiters are committed before their signallers.
        for (unsigned o = 0; o < 3; ++o) {
            unsigned q = orders[f % 6][o];
            for (unsigned k = 0; k < Steps; ++k) {
                if (queueOf(k) != q) continue;
                uint64_t seq = ++committed[q];
                [commands[k] addCompletedHandler:^(id<MTLCommandBuffer> cb) {
                    (void)cb;
                    uint64_t before = atomic_exchange(&handled[q], seq);
                    if (before + 1 != seq)
                        fail("handler order on queue %u: expected %llu after %llu, found %llu", q, before + 1, before, seq);
                }];
                [commands[k] commit];
            }
        }
        if (f) release(f - 1);
        const uint32_t *got = result[s];
        [frames end:group check:^{
            uint32_t count = 0, hash = 0x811C9DC5u, log[30] = {0};
            for (unsigned k = 0; k < Steps; ++k) {
                if (queueOf(k) == 2) {
                    expect(got[32 + 2 * k], count, "witness count before blit step", k);
                    expect(got[33 + 2 * k], hash, "witness hash before blit step", k);
                    continue;
                }
                uint32_t token = k == 9 ? (uint16_t)mix32(f, 9) : k == 18 ? (uint16_t)mix32(f, 18) : 0;
                uint32_t value = k << 16 | token;
                log[count++] = value;
                hash = hash * 0x01000193u + value;
            }
            expect(got[0], count, "chain count", 0);
            for (unsigned i = 0; i < count; ++i) expect(got[2 + i], log[i], "execution order (step<<16|token)", i);
            expect(got[1], hash, "chain hash", 0);
        }];
        last = f;
    }
    release(last);
    [frames drain];
    [frames report];
    expect(atomic_load(&heard), last + 1, "listener blocks run", 0);
    for (unsigned q = 0; q < 3; ++q) expect(atomic_load(&handled[q]), committed[q], "handlers run on queue", q);
}

// ---- 3. alias ------------------------------------------------------------
enum { Seeds = 64 };
static void aliasScenario(Context *x) {
    static const struct { uint32_t w, h, words; } shape[2] = {{512, 512, 256 * 1024}, {384, 640, 192 * 1024}};
    id<MTLDevice> device = x->device;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLComputePipelineState> fillImage = compute(x, @"flow_alias_fill_texture"),
                                fillData = compute(x, @"flow_alias_fill_buffer"),
                                hashImage = compute(x, @"flow_alias_hash_texture"),
                                hashData = compute(x, @"flow_alias_hash_buffer");
    MTLTextureDescriptor *image[2];
    NSUInteger need_ = 0, align = 1;
    for (unsigned p = 0; p < 2; ++p) {
        image[p] = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:shape[p].w
                                                                     height:shape[p].h mipmapped:NO];
        image[p].storageMode = MTLStorageModePrivate;
        image[p].usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        MTLSizeAndAlign t = [device heapTextureSizeAndAlignWithDescriptor:image[p]],
                        b = [device heapBufferSizeAndAlignWithLength:shape[p].words * 4
                                                             options:MTLResourceStorageModePrivate];
        need(t.size && t.align && b.size && b.align, "size heap resources");
        NSUInteger pair = (t.size + b.align - 1) / b.align * b.align + b.size;
        need_ = MAX(need_, pair);
        align = MAX(align, MAX(t.align, b.align));
    }
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.storageMode = MTLStorageModePrivate;
    hd.type = MTLHeapTypeAutomatic;
    hd.hazardTrackingMode = MTLHazardTrackingModeUntracked;
    hd.size = need_ + align; // The peak of one frame. Frames share it.
    id<MTLHeap> heap = [device newHeapWithDescriptor:hd];
    need(heap != nil, "create the private heap");
    id<MTLFence> first = [device newFence], second = [device newFence];
    need(first && second, "create fences");
    static uint32_t want[Seeds][4];
    for (unsigned seed = 0; seed < Seeds; ++seed)
        for (unsigned p = 0; p < 2; ++p) {
            uint32_t h = 0, texels = shape[p].w * shape[p].h, imageSeed = seed * 4 + p * 2 + 1;
            for (uint32_t i = 0; i < texels; ++i) h += mix32(i, mix32(imageSeed, i));
            want[seed][2 * p] = h;
            h = 0;
            for (uint32_t i = 0; i < shape[p].words; ++i) h += mix32(i, mix32(imageSeed + 1, i));
            want[seed][2 * p + 1] = h;
        }
    id<MTLBuffer> results[InFlight];
    uint32_t *result[InFlight];
    for (unsigned s = 0; s < InFlight; ++s) {
        results[s] = makeBuffer(device, 16, MTLStorageModeShared);
        result[s] = pointer(results[s]);
    }
    Frames *frames = [[Frames alloc] initWith:x budget:3];
    uint32_t f;
    while ([frames more:&f]) @autoreleasepool {
        unsigned s = f % InFlight;
        uint32_t seed = f % Seeds;
        dispatch_group_t group = [frames group];
        id<MTLCommandBuffer> cb = newCommands(queue);
        memset(result[s], 0, 16);
        for (unsigned p = 0; p < 2; ++p) {
            id<MTLTexture> tex = [heap newTextureWithDescriptor:image[p]];
            if (!tex) fail("transient texture %u: the heap (%lu bytes, used %lu) refused it although everything "
                           "older was made aliasable", p, (unsigned long)heap.size, (unsigned long)heap.usedSize);
            id<MTLBuffer> data = [heap newBufferWithLength:shape[p].words * 4 options:MTLResourceStorageModePrivate];
            if (!data) fail("transient buffer %u (%u bytes): the heap (%lu bytes, used %lu) refused it although "
                            "everything older was made aliasable", p, shape[p].words * 4, (unsigned long)heap.size,
                            (unsigned long)heap.usedSize);
            uint32_t imageSeed = seed * 4 + p * 2 + 1, dataSeed = imageSeed + 1;
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            if (p) [e waitForFence:first];
            else if (f) [e waitForFence:second];
            [e setComputePipelineState:fillImage];
            [e setTexture:tex atIndex:0];
            [e setBytes:&imageSeed length:4 atIndex:0];
            [e dispatchThreads:MTLSizeMake(shape[p].w, shape[p].h, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [e setComputePipelineState:fillData];
            [e setBuffer:data offset:0 atIndex:0];
            [e setBytes:&dataSeed length:4 atIndex:1];
            dispatch1(e, shape[p].words);
            [e memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures];
            [e setComputePipelineState:hashImage];
            [e setTexture:tex atIndex:0];
            [e setBuffer:results[s] offset:8 * p atIndex:0];
            [e dispatchThreads:MTLSizeMake(shape[p].w, shape[p].h, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [e setComputePipelineState:hashData];
            [e setBuffer:data offset:0 atIndex:0];
            [e setBuffer:results[s] offset:8 * p + 4 atIndex:1];
            dispatch1(e, shape[p].words);
            [e updateFence:p ? second : first];
            [e endEncoding];
            [tex makeAliasable];
            [data makeAliasable];
        }
        track(group, cb);
        [cb commit];
        const uint32_t *got = result[s];
        [frames end:group check:^{
            static const char *const name[4] = {"first texture hash", "first buffer hash",
                                                "aliasing texture hash", "aliasing buffer hash"};
            for (unsigned i = 0; i < 4; ++i) expect(got[i], want[seed][i], name[i], seed);
        }];
    }
    [frames drain];
    [frames report];
}

// ---- 4. churn ------------------------------------------------------------
enum { Cells = 128, Direct = 160, Samplers = 8 };
static uint32_t texel(uint32_t tag, unsigned x, unsigned y) {
    // Bytes R, G, B, A.
    return ((tag + x * 17) & 255) | (((tag >> 8) + y * 29) & 255) << 8 | (((tag >> 16) + x + 4 * y) & 255) << 16 |
           0xff000000u;
}
static void fillImage(id<MTLTexture> t, uint32_t tag, NSUInteger slice) {
    uint32_t pixels[16];
    for (unsigned i = 0; i < 16; ++i) pixels[i] = texel(tag, i % 4, i / 4);
    [t replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 slice:slice withBytes:pixels bytesPerRow:16
       bytesPerImage:0];
}
static void churnScenario(Context *x) {
    id<MTLDevice> device = x->device;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLRenderPipelineState> cells =
        render(x, @"flow_cell_vertex", @"flow_cell_fragment", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, NO);
    id<MTLComputePipelineState> directly = compute(x, @"flow_direct");
    id<MTLSharedEvent> gate = [device newSharedEvent];
    need(gate != nil, "create the gate");
    typedef struct { MTLResourceID image, pick; uint64_t tag; } Entry;
    _Static_assert(sizeof(Entry) == 24, "argument layout");
    id<MTLTexture> targets[InFlight];
    id<MTLBuffer> tables[InFlight], outs[InFlight];
    Entry *entry[InFlight];
    uint32_t *out[InFlight];
    // Indirectly used objects stay alive until their frame has completed.
    NSMutableArray *held[InFlight];
    for (unsigned s = 0; s < InFlight; ++s) {
        targets[s] = makeTexture(device, MTLPixelFormatRGBA8Unorm, 64, 32,
                                 MTLTextureUsageRenderTarget, MTLStorageModeShared);
        tables[s] = makeBuffer(device, Cells * sizeof(Entry), MTLStorageModeShared);
        entry[s] = pointer(tables[s]);
        outs[s] = makeBuffer(device, Direct * 8, MTLStorageModeShared);
        out[s] = pointer(outs[s]);
    }
    MTLTextureDescriptor *plain = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:4 height:4 mipmapped:NO];
    plain.storageMode = MTLStorageModeShared;
    plain.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    MTLTextureDescriptor *layered = [plain copy];
    layered.textureType = MTLTextureType2DArray;
    layered.arrayLength = 2;
    Frames *frames = [[Frames alloc] initWith:x budget:4];
    uint32_t f, last = 0;
    uint64_t objects = 0;
    while ([frames more:&f]) @autoreleasepool {
        unsigned s = f % InFlight;
        dispatch_group_t group = [frames group];
        NSMutableArray *keep = [NSMutableArray array];
        static uint32_t want[InFlight][32 * 64];
        // Creation happens while the previous frame is committed and blocked
        // on the gate, so anything reused too early is visibly overwritten.
        id<MTLSamplerState> picks[Samplers];
        unsigned address[Samplers];
        for (unsigned i = 0; i < Samplers; ++i) {
            static const MTLSamplerAddressMode modes[4] = {MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat,
                                                           MTLSamplerAddressModeClampToEdge,
                                                           MTLSamplerAddressModeClampToZero};
            address[i] = (f + i) % 4;
            MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
            d.supportArgumentBuffers = YES;
            d.sAddressMode = d.tAddressMode = modes[address[i]];
            d.minFilter = d.magFilter = (f + i / 4) & 1 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
            picks[i] = [device newSamplerStateWithDescriptor:d];
            need(picks[i] != nil, "create a sampler");
            [keep addObject:picks[i]];
        }
        id<MTLBuffer> tags[Cells];
        id<MTLTexture> images[Cells], roots[Cells];
        uint32_t color[Cells];
        for (unsigned c = 0; c < Cells; ++c) {
            uint32_t tag = mix32(f + 1, c);
            tags[c] = makeBuffer(device, 256, MTLStorageModeShared);
            *(uint32_t *)pointer(tags[c]) = tag;
            unsigned kind = (c + f) % 4, slice = 0;
            BOOL swap = kind == 3;
            if (kind == 2) { // One slice of an array, seen as a plain 2D view.
                roots[c] = [device newTextureWithDescriptor:layered];
                need(roots[c] != nil, "create an array texture");
                slice = (c / 4) & 1;
                fillImage(roots[c], tag ^ 0x00ffffff, 1 - slice);
                fillImage(roots[c], tag, slice);
                images[c] = [roots[c] newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                        textureType:MTLTextureType2D levels:NSMakeRange(0, 1)
                                                             slices:NSMakeRange(slice, 1)];
            } else {
                roots[c] = [device newTextureWithDescriptor:plain];
                need(roots[c] != nil, "create a texture");
                fillImage(roots[c], tag, 0);
                images[c] = !swap ? roots[c]
                                  : [roots[c] newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                textureType:MTLTextureType2D levels:NSMakeRange(0, 1)
                                                                     slices:NSMakeRange(0, 1)
                                                                    swizzle:MTLTextureSwizzleChannelsMake(
                                                                                MTLTextureSwizzleBlue,
                                                                                MTLTextureSwizzleGreen,
                                                                                MTLTextureSwizzleRed,
                                                                                MTLTextureSwizzleAlpha)];
            }
            need(images[c] != nil, "create a texture view");
            [keep addObject:tags[c]];
            [keep addObject:roots[c]];
            [keep addObject:images[c]];
            objects += 2 + (images[c] != roots[c]);
            // u = 1.375 lands on column 1, 2, 3 or outside, by address mode. v on row 1.
            static const int column[4] = {1, 2, 3, -1};
            unsigned pick = (c * 5 + f) % Samplers;
            int col = column[address[pick]];
            uint32_t v = col < 0 ? 0 : texel(tag, (unsigned)col, 1);
            if (swap && col >= 0) v = (v & 0xff00ff00u) | (v & 255) << 16 | (v >> 16 & 255);
            color[c] = (v & 0x00ffffffu) | (tag & 255) << 24;
            if (c % 29 == 0) {
                uint32_t back[16];
                CHECKED({
                    [images[c] getBytes:back bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0];
                    for (unsigned i = 0; i < 16; ++i) {
                        uint32_t e = texel(tag, i % 4, i / 4);
                        if (swap) e = (e & 0xff00ff00u) | (e & 255) << 16 | (e >> 16 & 255);
                        // getBytes returns storage bytes: a swizzled view does not reorder them.
                        if (swap) e = texel(tag, i % 4, i / 4);
                        expect(back[i], e, "getBytes right after replaceRegion", c * 16 + i);
                    }
                });
            }
        }
        for (unsigned c = 0; c < Cells; ++c) {
            unsigned pick = (c * 5 + f) % Samplers;
            entry[s][c] = (Entry){images[c].gpuResourceID, picks[pick].gpuResourceID, tags[c].gpuAddress};
        }
        uint32_t directTag[Direct], directTexel[Direct];
        id<MTLCommandBuffer> cb = newCommands(queue);
        if (f) gate.signaledValue = f; // Releases the previous frame.
        [cb encodeWaitForEvent:gate value:f + 1ull];
        @autoreleasepool {
            // Bound directly: the command buffer retains them, the only other
            // references disappear right after the commit.
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:directly];
            [e setBuffer:outs[s] offset:0 atIndex:1];
            for (uint32_t i = 0; i < Direct; ++i) {
                directTag[i] = mix32(f + 1, 4096 + i);
                directTexel[i] = texel(directTag[i], 0, 0);
                id<MTLBuffer> one = makeBuffer(device, 64, MTLStorageModeShared);
                *(uint32_t *)pointer(one) = directTag[i];
                id<MTLTexture> t = [device newTextureWithDescriptor:plain];
                need(t != nil, "create a texture");
                fillImage(t, directTag[i], 0);
                [e setBuffer:one offset:0 atIndex:0];
                [e setBytes:&i length:4 atIndex:2];
                [e setTexture:t atIndex:0];
                dispatch1(e, 1);
                objects += 2;
            }
            [e endEncoding];
        }
        id<MTLRenderCommandEncoder> r = renderPass(cb, targets[s], MTLLoadActionClear);
        [r setRenderPipelineState:cells];
        [r setFragmentBuffer:tables[s] offset:0 atIndex:0];
        for (unsigned c = 0; c < Cells; ++c) {
            [r useResource:images[c] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
            [r useResource:tags[c] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        }
        [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:Cells];
        [r endEncoding];
        for (unsigned p = 0; p < 32 * 64; ++p) want[s][p] = color[(p / 64 / 4) * 16 + (p % 64) / 4];
        track(group, cb);
        [cb commit];
        held[s] = keep;
        uint32_t *gotDirect = out[s];
        id<MTLTexture> target = targets[s];
        NSData *tagsWant = [NSData dataWithBytes:directTag length:sizeof directTag],
               *texelWant = [NSData dataWithBytes:directTexel length:sizeof directTexel];
        [frames end:group check:^{
            uint32_t got[32 * 64];
            [target getBytes:got bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 32) mipmapLevel:0];
            for (unsigned p = 0; p < 32 * 64; ++p)
                if (got[p] != want[s][p])
                    fail("cell %u pixel %u (texture, sampler or buffer index): expected RGBA 0x%08x, found 0x%08x",
                         (p / 64 / 4) * 16 + (p % 64) / 4, p, want[s][p], got[p]);
            const uint32_t *t = tagsWant.bytes, *px = texelWant.bytes;
            for (unsigned i = 0; i < Direct; ++i) {
                expect(gotDirect[2 * i], t[i], "directly bound released buffer", i);
                expect(gotDirect[2 * i + 1], px[i], "directly bound released texture", i);
            }
        }];
        last = f;
    }
    gate.signaledValue = last + 1ull;
    [frames drain];
    [frames report];
    printf("churn     objects created=%llu\n", objects);
}

// ---- 5. readback ---------------------------------------------------------
enum { DataWords = 256 * 1024 };
static void readbackScenario(Context *x) {
    id<MTLDevice> device = x->device;
    id<MTLCommandQueue> producer = [device newCommandQueue], consumer = [device newCommandQueue];
    id<MTLComputePipelineState> produce = compute(x, @"flow_produce"), count = compute(x, @"flow_count"),
                                consume = compute(x, @"flow_consume");
    id<MTLRenderPipelineState> rect =
        render(x, @"flow_rect_vertex", @"flow_rect_fragment", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, NO);
    id<MTLTexture> target = makeTexture(device, MTLPixelFormatRGBA8Unorm, 256, 256, MTLTextureUsageRenderTarget,
                                        MTLStorageModePrivate);
    id<MTLSharedEvent> event = [device newSharedEvent];
    need(event != nil, "create the event");
    id<MTLBuffer> data[InFlight], made[InFlight], visibility[InFlight], second[InFlight], out[InFlight];
    uint32_t *word[InFlight], *first[InFlight], *later[InFlight], *result[InFlight];
    for (unsigned s = 0; s < InFlight; ++s) {
        data[s] = makeBuffer(device, DataWords * 4, MTLStorageModeShared);
        word[s] = pointer(data[s]);
        made[s] = makeBuffer(device, 64, MTLStorageModePrivate);
        visibility[s] = makeBuffer(device, 16, MTLStorageModeShared);
        first[s] = pointer(visibility[s]);
        second[s] = makeBuffer(device, 16, MTLStorageModeShared);
        later[s] = pointer(second[s]);
        out[s] = makeBuffer(device, 16, MTLStorageModeShared);
        result[s] = pointer(out[s]);
    }
    Frames *frames = [[Frames alloc] initWith:x budget:3];
    uint32_t f;
    while ([frames more:&f]) @autoreleasepool {
        unsigned s = f % InFlight;
        dispatch_group_t group = [frames group];
        memset(result[s], 0, 16);
        id<MTLCommandBuffer> a = newCommands(producer), b = newCommands(consumer);
        id<MTLComputeCommandEncoder> e = [a computeCommandEncoder];
        [e setComputePipelineState:produce];
        [e setBuffer:data[s] offset:0 atIndex:0];
        [e setBuffer:made[s] offset:0 atIndex:1];
        [e setBytes:&f length:4 atIndex:2];
        dispatch1(e, DataWords);
        [e endEncoding];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.visibilityResultBuffer = visibility[s];
        id<MTLRenderCommandEncoder> r = [a renderCommandEncoderWithDescriptor:pass];
        need(r != nil, "start the visibility pass");
        [r setRenderPipelineState:rect];
        [r setVertexBuffer:made[s] offset:0 atIndex:0];
        [r setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
        [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [r endEncoding];
        [a encodeSignalEvent:event value:(uint64_t)f * 2 + 1];

        // Everything the consumer dispatches and draws comes from the GPU.
        [b encodeWaitForEvent:event value:(uint64_t)f * 2 + 1];
        e = [b computeCommandEncoder];
        [e setComputePipelineState:count];
        [e setBuffer:out[s] offset:0 atIndex:0];
        [e dispatchThreadgroupsWithIndirectBuffer:made[s] indirectBufferOffset:0
                            threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [e setComputePipelineState:consume];
        [e setBuffer:visibility[s] offset:0 atIndex:0];
        [e setBuffer:data[s] offset:0 atIndex:1];
        [e setBuffer:out[s] offset:0 atIndex:2];
        dispatch1(e, 2);
        [e endEncoding];
        pass.visibilityResultBuffer = second[s];
        r = [b renderCommandEncoderWithDescriptor:pass];
        need(r != nil, "start the indirect draw pass");
        [r setRenderPipelineState:rect];
        [r setVertexBuffer:made[s] offset:0 atIndex:0];
        [r setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
        [r drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:made[s] indirectBufferOffset:12];
        [r endEncoding];
        [b encodeSignalEvent:event value:(uint64_t)f * 2 + 2];
        track(group, a);
        track(group, b);
        if (f & 1) { [b commit]; [a commit]; }
        else { [a commit]; [b commit]; }
        // Read the producer's bytes on its event, possibly before its handlers.
        waitValue(event, (uint64_t)f * 2 + 1, "the producer");
        // Every 61st word, another residue each frame, and everything now and then.
        uint32_t step = f % 64 ? 61 : 1;
        CHECKED(for (uint32_t i = step > 1 ? f % step : 0; i < DataWords; i += step)
                    if (word[s][i] != mix32(f, i)) expect(word[s][i], mix32(f, i), "data read after the event", i););
        const uint32_t *got = result[s], *v = first[s], *w = later[s];
        [frames end:group check:^{
            uint64_t area = (uint64_t)(f % 97 + 1) * (f % 61 + 3);
            expect(v[0], area, "producer occlusion count", 0);
            expect(got[0], (f % 13 + 1) * 32, "indirect dispatch thread count", 0);
            expect(got[1], area, "occlusion count read by the other queue", 0);
            expect(got[2], 0, "occlusion count high word", 0);
            uint32_t sum = 0;
            for (uint32_t k = 0; k < 1024; ++k) sum += mix32(k, mix32(f, k * 256 + 255));
            expect(got[3], sum, "producer data seen by the other queue", 0);
            expect(w[0], area * (f % 3 + 1), "samples of the GPU-written indirect draw", 0);
        }];
    }
    [frames drain];
    [frames report];
}

// ---- 6. draw -------------------------------------------------------------
enum { Width = 1920, Height = 1080, Variants = 4, ConstantStride = 256 };
typedef struct { uint32_t color; float depth; uint32_t seed, loops; } DrawConstants;
typedef struct { uint32_t x, y, w, h; DrawConstants c; BOOL blended; } DrawItem;

static DrawItem drawItem(unsigned variant, uint32_t d, uint32_t draws, uint32_t loops) {
    DrawItem item;
    uint32_t a = mix32(variant + 11, d * 4), b = mix32(variant + 11, d * 4 + 1), c = mix32(variant + 11, d * 4 + 2);
    item.w = 16 + a % 240;
    item.h = 16 + (a >> 12) % 144;
    item.x = b % (Width - item.w);
    item.y = (b >> 13) % (Height - item.h);
    item.blended = d >= draws * 2 / 3;
    // Depths are multiples of 1/4096: exact in float32.
    item.c = (DrawConstants){c & (item.blended ? 0x3f3f3fu : 0xffffffu), (float)(1 + (c >> 8) % 4094) / 4096.f,
                             mix32(variant, d), loops};
    return item;
}
// The CPU rasterizes the same rectangles and applies the same post process.
static void drawExpected(unsigned variant, uint32_t draws, uint32_t loops, uint8_t *bgra) {
    uint8_t *color = calloc(Width * Height, 4);
    float *depth = malloc(Width * Height * sizeof(float));
    need(color && depth, "allocate the reference image");
    for (uint32_t i = 0; i < Width * Height; ++i) depth[i] = 1.f;
    for (uint32_t d = 0; d < draws; ++d) {
        DrawItem item = drawItem(variant, d, draws, loops);
        uint32_t z = item.c.seed;
        for (uint32_t i = 0; i < loops; ++i) z = z * 1664525u + 1013904223u;
        uint8_t rgba[4] = {item.c.color & 255, item.c.color >> 8 & 255, item.c.color >> 16 & 255, (uint8_t)(z >> 26)};
        for (uint32_t y = item.y; y < item.y + item.h; ++y)
            for (uint32_t x = item.x; x < item.x + item.w; ++x) {
                uint32_t at = y * Width + x;
                if (!(item.c.depth < depth[at])) continue;
                if (!item.blended) depth[at] = item.c.depth;
                for (unsigned k = 0; k < 4; ++k) {
                    unsigned v = rgba[k] + (item.blended ? color[4 * at + k] : 0);
                    color[4 * at + k] = v > 255 ? 255 : (uint8_t)v;
                }
            }
    }
    for (uint32_t y = 0; y < Height; ++y)
        for (uint32_t x = 0; x < Width; ++x) {
            const uint8_t *a = color + 4 * (y * Width + x), *b = color + 4 * (y * Width + MIN(x + 1, Width - 1u));
            uint8_t *o = bgra + 4 * (y * Width + x);
            o[2] = (uint8_t)((a[0] + b[0]) / 2);
            o[1] = (uint8_t)(a[1] ^ (x & 255));
            o[0] = (uint8_t)((a[2] + (y & 255)) & 255);
            o[3] = (uint8_t)(255 - a[3]);
        }
    free(color);
    free(depth);
}

static void drawScenario(Context *x) {
    id<MTLDevice> device = x->device;
    uint32_t draws = 600 * x->weight, loops = 8 * x->weight;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLRenderPipelineState> opaque = render(x, @"flow_draw_vertex", @"flow_draw_fragment",
                                               MTLPixelFormatBGRA8Unorm, MTLPixelFormatDepth32Float, NO),
                               blended = render(x, @"flow_draw_vertex", @"flow_draw_fragment",
                                                MTLPixelFormatBGRA8Unorm, MTLPixelFormatDepth32Float, YES);
    id<MTLComputePipelineState> post = compute(x, @"flow_post"), hash = compute(x, @"flow_image_hash");
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionLess;
    dd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> writing = [device newDepthStencilStateWithDescriptor:dd];
    dd.depthWriteEnabled = NO;
    id<MTLDepthStencilState> testing = [device newDepthStencilStateWithDescriptor:dd];
    need(writing && testing, "create depth states");
    id<MTLTexture> color = makeTexture(device, MTLPixelFormatBGRA8Unorm, Width, Height,
                                       MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, MTLStorageModePrivate),
                   depth = makeTexture(device, MTLPixelFormatDepth32Float, Width, Height, MTLTextureUsageRenderTarget,
                                       MTLStorageModePrivate),
                   final = makeTexture(device, MTLPixelFormatBGRA8Unorm, Width, Height,
                                       MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
                                           MTLTextureUsageShaderWrite, MTLStorageModePrivate);
    static uint8_t *image[Variants];
    uint32_t wantHash[Variants];
    for (unsigned v = 0; v < Variants; ++v) {
        image[v] = malloc(Width * Height * 4);
        need(image[v] != NULL, "allocate the reference image");
        drawExpected(v, draws, loops, image[v]);
        uint32_t h = 0;
        for (uint32_t i = 0; i < Width * Height; ++i) {
            const uint8_t *p = image[v] + 4 * i; // Shader order is R, G, B, A.
            h += mix32(i, p[2] | p[1] << 8 | p[0] << 16 | (uint32_t)p[3] << 24);
        }
        wantHash[v] = h;
        progress();
    }
    // Ring of per draw constants and vertices, written through fixed pointers.
    id<MTLBuffer> constants = makeBuffer(device, InFlight * draws * ConstantStride, MTLStorageModeShared),
                  vertices = makeBuffer(device, InFlight * draws * 6 * 8, MTLStorageModeShared);
    uint8_t *constant = pointer(constants);
    float *vertex = pointer(vertices);
    id<MTLBuffer> hashes[InFlight], copies[InFlight];
    uint32_t *hashed[InFlight];
    uint8_t *copied[InFlight];
    for (unsigned s = 0; s < InFlight; ++s) {
        hashes[s] = makeBuffer(device, 4, MTLStorageModeShared);
        hashed[s] = pointer(hashes[s]);
        copies[s] = makeBuffer(device, Width * Height * 4, MTLStorageModeShared);
        copied[s] = pointer(copies[s]);
    }
    printf("draw      load: draws=%u fragment_loops=%u (--weight %u)\n", draws, loops, x->weight);
    Frames *frames = [[Frames alloc] initWith:x budget:4];
    uint32_t f;
    while ([frames more:&f]) @autoreleasepool {
        unsigned s = f % InFlight, variant = f % Variants;
        // Full byte comparison now and then. The hash covers every frame.
        BOOL full = f % 32 == 0 || (x->frames && f + 1 == x->frames);
        dispatch_group_t group = [frames group];
        for (uint32_t d = 0; d < draws; ++d) {
            DrawItem item = drawItem(variant, d, draws, loops);
            memcpy(constant + ((size_t)s * draws + d) * ConstantStride, &item.c, sizeof item.c);
            float x0 = item.x, y0 = item.y, x1 = item.x + item.w, y1 = item.y + item.h;
            const float corners[12] = {x0, y0, x1, y0, x0, y1, x0, y1, x1, y0, x1, y1};
            memcpy(vertex + ((size_t)s * draws + d) * 12, corners, sizeof corners);
        }
        *hashed[s] = 0;
        id<MTLCommandBuffer> cb = newCommands(queue);
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = color;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        pass.depthAttachment.texture = depth;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionDontCare;
        pass.depthAttachment.clearDepth = 1;
        id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
        need(r != nil, "start the scene pass");
        [r setRenderPipelineState:opaque];
        [r setDepthStencilState:writing];
        [r setVertexBuffer:vertices offset:(NSUInteger)s * draws * 48 atIndex:0];
        [r setVertexBuffer:constants offset:(NSUInteger)s * draws * ConstantStride atIndex:1];
        for (uint32_t d = 0; d < draws; ++d) {
            if (d == draws * 2 / 3) {
                [r setRenderPipelineState:blended];
                [r setDepthStencilState:testing];
            }
            [r setVertexBufferOffset:((NSUInteger)s * draws + d) * ConstantStride atIndex:1];
            [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:d * 6 vertexCount:6];
        }
        [r endEncoding];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:post];
        [e setTexture:color atIndex:0];
        [e setTexture:final atIndex:1];
        [e dispatchThreads:MTLSizeMake(Width, Height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [e endEncoding];
        e = [cb computeCommandEncoder];
        [e setComputePipelineState:hash];
        [e setTexture:final atIndex:0];
        [e setBuffer:hashes[s] offset:0 atIndex:0];
        [e dispatchThreads:MTLSizeMake((Width + 63) / 64, Height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [e endEncoding];
        if (full) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromTexture:final sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(Width, Height, 1) toBuffer:copies[s] destinationOffset:0
           destinationBytesPerRow:Width * 4 destinationBytesPerImage:Width * Height * 4];
            [blit endEncoding];
        }
        track(group, cb);
        [cb commit];
        const uint32_t *got = hashed[s];
        const uint8_t *bytes = copied[s], *reference = image[variant];
        uint32_t want = wantHash[variant];
        [frames end:group check:^{
            if (full && memcmp(bytes, reference, Width * Height * 4))
                for (uint32_t i = 0; i < Width * Height * 4; ++i)
                    if (bytes[i] != reference[i])
                        fail("image variant %u pixel (%u,%u) channel %u of BGRA: expected %u, found %u", variant,
                             i / 4 % Width, i / 4 / Width, i % 4, reference[i], bytes[i]);
            expect(*got, want, "image hash of variant", variant);
        }];
    }
    [frames drain];
    [frames report];
    for (unsigned v = 0; v < Variants; ++v) free(image[v]);
}

// ---- 7. error (only by name) ----------------------------------------------
static void errorScenario(Context *x) {
    if (!x->external) {
        // Metal has no defined way to make a command fail: a bad dispatch is
        // undefined behaviour or a validation abort.
        printf("error     not applicable on the reference device\n");
        return;
    }
    id<MTLDevice> device = x->device;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLComputePipelineState> count = compute(x, @"flow_count");
    id<MTLBuffer> out = makeBuffer(device, 4, MTLStorageModeShared);
    static _Atomic unsigned scheduled, completed;
    id<MTLCommandBuffer> list[3];
    dispatch_group_t group = dispatch_group_create();
    for (unsigned i = 0; i < 3; ++i) {
        list[i] = newCommands(queue);
        id<MTLComputeCommandEncoder> e = [list[i] computeCommandEncoder];
        [e setComputePipelineState:count];
        [e setBuffer:out offset:0 atIndex:0];
        // The middle one asks for a threadgroup far beyond the pipeline limit.
        NSUInteger threads = i == 1 ? count.maxTotalThreadsPerThreadgroup * 64 : 1;
        [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(threads, 1, 1)];
        [e endEncoding];
        dispatch_group_enter(group);
        [list[i] addScheduledHandler:^(id<MTLCommandBuffer> cb) { (void)cb; atomic_fetch_add(&scheduled, 1); }];
        [list[i] addCompletedHandler:^(id<MTLCommandBuffer> cb) {
            (void)cb;
            atomic_fetch_add(&completed, 1);
            dispatch_group_leave(group);
        }];
    }
    for (unsigned i = 0; i < 3; ++i) [list[i] commit];
    if (dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, WaitSeconds * NSEC_PER_SEC)))
        die(2, "timeout: completed handlers run %u of 3", atomic_load(&completed));
    [list[2] waitUntilCompleted];
    expect(atomic_load(&scheduled), 3, "scheduled handlers", 0);
    expect(atomic_load(&completed), 3, "completed handlers", 0);
    expect(list[0].status, MTLCommandBufferStatusCompleted, "status of the command buffer before the bad one", 0);
    expect(list[1].status, MTLCommandBufferStatusError, "status of the rejected command buffer", 1);
    need(list[1].error != nil, "read the error of the rejected command buffer");
    printf("error     passed: rejected with \"%s\"; the next command buffer ended with status %lu; "
           "3 scheduled and 3 completed handlers\n",
           list[1].error.localizedDescription.UTF8String, (unsigned long)list[2].status);
}

// ---- 8. twin (only by name) ------------------------------------------------
// Shared memory that shaders read every way a video memory copy of it can go
// stale: a ring filled by several threads across command buffers, constants of
// thousands of draws by address and by slot, a large buffer of which a few
// pages change, a buffer the GPU writes whose counter the CPU resets to the
// same value every frame, and a buffer made again over the same heap bytes.
enum { TwinRingBytes = 64 << 20, TwinPieceWords = 64, TwinBatches = 8, TwinPieces = 640, TwinThreads = 4,
       TwinDraws = 4000, TwinSide = 64, TwinStaticWords = 8 << 20, TwinPagesChanged = 4, TwinSlotWords = 256,
       TwinWorkWords = 4096, TwinResetAt = 3 * TwinSlotWords + 64, TwinThreadsOfWork = 1000, TwinHeapBytes = 64 << 10 };
// Words of the readback: a sum per batch, then these, then the target.
enum { TwinStaticSum = TwinBatches, TwinHeapSlot, TwinHeapAddress, TwinBeforeCount, TwinBeforeSeed, TwinReset,
       TwinNotes, TwinPixels = 64, TwinReadWords = TwinPixels + TwinSide * TwinSide };
typedef struct { uint64_t constants, work; } TwinEntry;

static uint64_t threadCPU(void) { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }

static void twinScenario(Context *x) {
    id<MTLDevice> device = x->device;
    id<MTLCommandQueue> first = [device newCommandQueue], second = [device newCommandQueue];
    need(first && second, "create two queues");
    id<MTLSharedEvent> staticRead = [device newSharedEvent];
    id<MTLEvent> produced = [device newEvent];
    need(staticRead && produced, "create events");
    id<MTLComputePipelineState> reduce = compute(x, @"flow_ring_reduce"), before = compute(x, @"flow_twin_before"),
                                work = compute(x, @"flow_twin_work"), bulk = compute(x, @"flow_twin_bulk"),
                                address = compute(x, @"flow_twin_address");
    id<MTLRenderPipelineState> draw = render(x, @"flow_twin_vertex", @"flow_twin_fragment", MTLPixelFormatR32Uint,
                                             MTLPixelFormatInvalid, NO);
    id<MTLBuffer> ring = makeBuffer(device, TwinRingBytes, MTLStorageModeShared);
    id<MTLBuffer> still = makeBuffer(device, (NSUInteger)TwinStaticWords * 4, MTLStorageModeShared);
    id<MTLBuffer> written = makeBuffer(device, TwinWorkWords * 4, MTLStorageModeShared);
    // Only the CPU writes this page, before every commit: hot, sent from a copy.
    id<MTLBuffer> notes = makeBuffer(device, 16384, MTLStorageModeShared);
    uint32_t *noteWords = pointer(notes);
    uint32_t *ringWords = pointer(ring), *stillWords = pointer(still), *workWords = pointer(written);
    __block uint32_t stillSum = 0;
    for (uint32_t i = 0; i < TwinStaticWords; ++i) {
        stillWords[i] = mix32(i, 0x51a7);
        stillSum += mix32(i, stillWords[i]);
    }
    memset(workWords, 0, TwinWorkWords * 4);
    MTLSizeAndAlign fit = [device heapBufferSizeAndAlignWithLength:TwinHeapBytes
                                                           options:MTLResourceStorageModeShared];
    const NSUInteger stride = (fit.size + fit.align - 1) / fit.align * fit.align;
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.storageMode = MTLStorageModeShared;
    hd.type = MTLHeapTypePlacement;
    hd.size = stride * 2 * InFlight;
    id<MTLHeap> heap = [device newHeapWithDescriptor:hd];
    need(heap != nil, "create a shared heap");
    id<MTLBuffer> placed[InFlight] = {nil}, table[InFlight], heapTable[InFlight], sums[InFlight], back[InFlight];
    id<MTLTexture> target[InFlight];
    for (unsigned s = 0; s < InFlight; ++s) {
        table[s] = makeBuffer(device, TwinDraws * sizeof(TwinEntry), MTLStorageModeShared);
        heapTable[s] = makeBuffer(device, 8, MTLStorageModeShared);
        sums[s] = makeBuffer(device, TwinPixels * 4, MTLStorageModePrivate);
        back[s] = makeBuffer(device, TwinReadWords * 4, MTLStorageModeShared);
        target[s] = makeTexture(device, MTLPixelFormatR32Uint, TwinSide, TwinSide, MTLTextureUsageRenderTarget,
                                MTLStorageModePrivate);
    }
    // The ring's pieces are contiguous from the head; a batch never wraps.
    NSUInteger head = 0;
    const NSUInteger batchWords = (NSUInteger)TwinPieces * TwinPieceWords;
    static uint32_t expected[InFlight][TwinReadWords];
    static double gpuTotal;
    static uint64_t fillNanos, checkCPU;
    uint64_t bytesAt = 0, faultsAt = 0, processAt = 0, fillAt = 0, checkAt = 0;
    enum { Warm = 8 };
    gpuTotal = 0;
    fillNanos = checkCPU = 0;
    Frames *frames = [[Frames alloc] initWith:x budget:4];
    uint32_t f, begun = 0;
    while ([frames more:&f]) @autoreleasepool {
        const unsigned s = f % InFlight;
        dispatch_group_t group = [frames group];
        begun = f + 1;
        if (f == Warm) {
            struct rusage use;
            getrusage(RUSAGE_SELF, &use);
            processAt = (use.ru_utime.tv_sec + use.ru_stime.tv_sec) * 1000000000ull +
                        (use.ru_utime.tv_usec + use.ru_stime.tv_usec) * 1000ull;
            fillAt = fillNanos;
            checkAt = checkCPU;
            bytesAt = x->external ? RNMTwinBytes() : 0;
            faultsAt = x->external ? RNTReadStats().faults : 0;
        }
        NSMutableArray<id<MTLCommandBuffer>> *all = [NSMutableArray array];
        uint32_t *want = expected[s];
        memset(want, 0, sizeof expected[s]);
        // The static buffer may change only once the GPU is done reading it.
        if (f) waitValue(staticRead, f, "the previous frame's bulk read");
        uint64_t filling = threadCPU();
        for (uint32_t k = 0; k < TwinPagesChanged; ++k) {
            const uint32_t page = mix32(f, k) % (TwinStaticWords / 4096), at = page * 4096 + mix32(f, 100 + k) % 4000;
            for (uint32_t i = at; i < at + 64; ++i) {
                const uint32_t value = mix32(f + 1, i);
                stillSum += mix32(i, value) - mix32(i, stillWords[i]);
                stillWords[i] = value;
            }
        }
        want[TwinStaticSum] = stillSum;
        // The same count and a new seed: the count goes back to the value the
        // GPU never saw leave.
        uint32_t *slot = workWords + s * TwinSlotWords;
        const uint32_t seed = mix32(f, 0x3eed);
        slot[0] = 0;
        slot[1] = seed;
        want[TwinBeforeCount] = 0;
        want[TwinBeforeSeed] = seed;
        // Another buffer over the bytes of a released one. Twice as many places
        // as frames: a release reaches the heap some time after the last use.
        placed[s] = nil;
        placed[s] = [heap newBufferWithLength:TwinHeapBytes options:MTLResourceStorageModeShared
                                       offset:f % (2 * InFlight) * stride];
        need(placed[s] != nil, "place a buffer in the heap");
        uint32_t *over = pointer(placed[s]), heapSum = 0;
        for (uint32_t i = 0; i < TwinHeapBytes / 4; ++i) {
            over[i] = mix32(f + 7, i);
            heapSum += mix32(i, over[i]);
        }
        want[TwinHeapSlot] = want[TwinHeapAddress] = heapSum;
        const uint64_t where = placed[s].gpuAddress;
        need(where != 0 && ring.gpuAddress && written.gpuAddress, "get buffer GPU addresses");
        memcpy(pointer(heapTable[s]), &where, sizeof where);
        fillNanos += threadCPU() - filling;

        // Written by the GPU, waited for, and put back with no commit between:
        // nothing has looked at the bytes since the CPU last had this value.
        id<MTLCommandBuffer> cb = newCommands(first);
        id<MTLComputeCommandEncoder> counting = [cb computeCommandEncoder];
        [counting setComputePipelineState:work];
        [counting setBuffer:written offset:TwinResetAt * 4 atIndex:0];
        [counting setBuffer:written offset:TwinResetAt * 4 atIndex:1];
        dispatch1(counting, TwinThreadsOfWork);
        [counting endEncoding];
        track(group, cb);
        workWords[3 * TwinSlotWords + TwinBatches] = f;
        [cb commit];
        [cb waitUntilCompleted];
        expect(workWords[TwinResetAt], TwinThreadsOfWork, "count to put back", 0);
        workWords[TwinResetAt] = 0;
        want[TwinReset] = 0;
        [all addObject:cb];

        cb = newCommands(first);
        id<MTLBlitCommandEncoder> clear = [cb blitCommandEncoder];
        [clear fillBuffer:sums[s] range:NSMakeRange(0, TwinPixels * 4) value:0];
        [clear endEncoding];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:before];
        [e setBuffer:written offset:s * TwinSlotWords * 4 atIndex:0];
        [e setBuffer:sums[s] offset:TwinBeforeCount * 4 atIndex:1];
        dispatch1(e, 2);
        [e setBuffer:written offset:TwinResetAt * 4 atIndex:0];
        [e setBuffer:sums[s] offset:TwinReset * 4 atIndex:1];
        dispatch1(e, 1);
        [e setComputePipelineState:bulk];
        [e setBuffer:still offset:0 atIndex:0];
        [e setBuffer:sums[s] offset:TwinStaticSum * 4 atIndex:1];
        dispatch1(e, TwinStaticWords / 256);
        RingParam over32 = {0, TwinHeapBytes / 4};
        [e setComputePipelineState:reduce];
        [e setBuffer:placed[s] offset:0 atIndex:0];
        [e setBuffer:sums[s] offset:TwinHeapSlot * 4 atIndex:1];
        [e setBytes:&over32 length:sizeof over32 atIndex:2];
        dispatch1(e, (TwinHeapBytes / 4 + 63) / 64);
        [e setComputePipelineState:address];
        [e setBuffer:heapTable[s] offset:0 atIndex:0];
        [e setBuffer:sums[s] offset:TwinHeapAddress * 4 atIndex:1];
        [e useResource:placed[s] usage:MTLResourceUsageRead];
        dispatch1(e, TwinHeapBytes / 4);
        [e endEncoding];
        e = [cb computeCommandEncoder];
        [e setComputePipelineState:work];
        [e setBuffer:written offset:s * TwinSlotWords * 4 atIndex:0];
        [e setBuffer:written offset:s * TwinSlotWords * 4 atIndex:1];
        dispatch1(e, TwinThreadsOfWork);
        [e endEncoding];
        [cb encodeSignalEvent:staticRead value:f + 1ull];
        track(group, cb);
        workWords[3 * TwinSlotWords + TwinBatches + 1] = f;
        [cb commit];
        [all addObject:cb];

        TwinEntry *entries = pointer(table[s]);
        NSUInteger starts[TwinBatches];
        for (uint32_t b = 0; b < TwinBatches; ++b) {
            if (head + batchWords > TwinRingBytes / 4) head = 0;
            const NSUInteger start = starts[b] = head;
            head += batchWords;
            __block _Atomic uint32_t sum = 0;
            __block _Atomic uint64_t spent = 0;
            dispatch_apply(TwinThreads, DISPATCH_APPLY_AUTO, ^(size_t t) {
                const uint64_t at = threadCPU();
                uint32_t part = 0;
                for (uint32_t p = (uint32_t)t; p < TwinPieces; p += TwinThreads)
                    for (uint32_t w = p * TwinPieceWords; w < (p + 1) * TwinPieceWords; ++w) {
                        const uint32_t value = mix32(f * TwinBatches + b, w);
                        ringWords[start + w] = value;
                        part += mix32(w, value);
                    }
                atomic_fetch_add(&sum, part);
                atomic_fetch_add(&spent, threadCPU() - at);
            });
            want[b] = atomic_load(&sum);
            fillNanos += atomic_load(&spent);
            // A word of the page the GPU also writes, before every commit: the
            // tracker would keep such a page writable and compare it.
            workWords[3 * TwinSlotWords + b] = f;
            cb = newCommands(first);
            e = [cb computeCommandEncoder];
            RingParam p = {0, (uint32_t)batchWords};
            [e setComputePipelineState:reduce];
            [e setBuffer:ring offset:start * 4 atIndex:0];
            [e setBuffer:sums[s] offset:b * 4 atIndex:1];
            [e setBytes:&p length:sizeof p atIndex:2];
            dispatch1(e, (batchWords + 63) / 64);
            const NSUInteger note = s * TwinSlotWords + b * 16;
            noteWords[note] = want[TwinNotes + b] = mix32(f, 0x407 + b);
            [e setComputePipelineState:before];
            [e setBuffer:notes offset:note * 4 atIndex:0];
            [e setBuffer:sums[s] offset:(TwinNotes + b) * 4 atIndex:1];
            dispatch1(e, 1);
            [e endEncoding];
            if (b == TwinBatches - 1) [cb encodeSignalEvent:produced value:f + 1ull];
            track(group, cb);
            [cb commit];
            [all addObject:cb];
        }

        filling = threadCPU();
        const uint64_t slotAddress = written.gpuAddress + s * TwinSlotWords * 4;
        uint32_t counted[64];
        for (uint32_t i = 0; i < 64; ++i) counted[i] = mix32(seed, i);
        for (uint32_t d = 0; d < TwinDraws; ++d) {
            const NSUInteger batch = starts[d / (TwinDraws / TwinBatches)];
            const NSUInteger a = batch + (d % TwinPieces) * TwinPieceWords,
                             c = batch + ((d * 7 + 3) % TwinPieces) * TwinPieceWords;
            entries[d] = (TwinEntry){ring.gpuAddress + a * 4, slotAddress};
            want[TwinPixels + d] = mix32(mix32(mix32(ringWords[a], ringWords[a + 63]),
                                               mix32(ringWords[c], ringWords[c + 63])),
                                         mix32(counted[d & 63], counted[d * 7 & 63]));
        }
        fillNanos += threadCPU() - filling;
        const uint32_t side = TwinSide;
        for (uint32_t b = 0; b < TwinBatches; ++b) {
            cb = newCommands(second);
            if (!b) [cb encodeWaitForEvent:produced value:f + 1ull];
            id<MTLRenderCommandEncoder> r = renderPass(cb, target[s], b ? MTLLoadActionLoad : MTLLoadActionClear);
            [r setRenderPipelineState:draw];
            [r setVertexBuffer:table[s] offset:0 atIndex:0];
            [r setVertexBuffer:written offset:s * TwinSlotWords * 4 atIndex:2];
            [r setVertexBytes:&side length:sizeof side atIndex:3];
            [r useResource:ring usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
            [r useResource:written usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
            [r setVertexBuffer:ring offset:0 atIndex:1];
            for (uint32_t d = b * (TwinDraws / TwinBatches); d < (b + 1) * (TwinDraws / TwinBatches); ++d) {
                [r setVertexBufferOffset:(starts[b] + ((d * 7 + 3) % TwinPieces) * TwinPieceWords) * 4 atIndex:1];
                [r drawPrimitives:MTLPrimitiveTypePoint vertexStart:d vertexCount:1];
            }
            [r endEncoding];
            if (b == TwinBatches - 1) {
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit copyFromBuffer:sums[s] sourceOffset:0 toBuffer:back[s] destinationOffset:0
                                size:TwinPixels * 4];
                [blit copyFromTexture:target[s] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(TwinSide, TwinSide, 1) toBuffer:back[s]
                    destinationOffset:TwinPixels * 4 destinationBytesPerRow:TwinSide * 4
             destinationBytesPerImage:TwinSide * TwinSide * 4];
                [blit endEncoding];
            }
            track(group, cb);
            workWords[3 * TwinSlotWords + TwinBatches + 2 + b] = f;
            [cb commit];
            [all addObject:cb];
        }
        const uint32_t *got = pointer(back[s]), *result = slot;
        const uint32_t frame = f;
        [frames end:group check:^{
            const uint64_t at = threadCPU();
            for (uint32_t i = 0; i < TwinReadWords; ++i)
                if (got[i] != want[i])
                    expect(got[i], want[i], i < TwinBatches ? "ring batch sum" : i < TwinPixels
                           ? "sum (static, heap slot, heap address, count and seed before, reset count, notes)" : "draw", i < TwinPixels
                           ? i : i - TwinPixels);
            expect(result[0], TwinThreadsOfWork, "count the GPU left", 0);
            for (uint32_t i = 0; i < 64; ++i) expect(result[2 + i], mix32(mix32(frame, 0x3eed), i), "GPU word", i);
            double total = 0;
            for (id<MTLCommandBuffer> done in all) total += done.GPUEndTime - done.GPUStartTime;
            if (frame >= Warm) gpuTotal += total;
            checkCPU += threadCPU() - at;
        }];
    }
    [frames drain];
    [frames report];
    need(begun > Warm, "run past the first frames");
    const double counted = begun - Warm;
    struct rusage use;
    getrusage(RUSAGE_SELF, &use);
    const uint64_t process = (use.ru_utime.tv_sec + use.ru_stime.tv_sec) * 1000000000ull +
                             (use.ru_utime.tv_usec + use.ru_stime.tv_usec) * 1000ull;
    printf("twin      gpu=%.3f ms/frame refreshed=%.0f bytes/frame faults=%.1f/frame cpu=%.2f ms/frame "
           "(of it filling %.2f)\n",
           gpuTotal * 1e3 / counted, x->external ? (RNMTwinBytes() - bytesAt) / counted : 0,
           x->external ? (RNTReadStats().faults - faultsAt) / counted : 0,
           (process - processAt - (checkCPU - checkAt)) / counted / 1e6, (fillNanos - fillAt) / counted / 1e6);
}

// A twin asked for by a slot first and by address later: what the tracker knows
// about the bytes the GPU writes has to outlive the upgrade.
static void upgradeScenario(Context *x) {
    id<MTLDevice> device = x->device;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLComputePipelineState> work = compute(x, @"flow_twin_work"), read = compute(x, @"flow_twin_before");
    id<MTLBuffer> b = makeBuffer(device, 16384, MTLStorageModeShared);
    id<MTLBuffer> scratch = makeBuffer(device, 16384, MTLStorageModePrivate);
    id<MTLBuffer> out = makeBuffer(device, 16384, MTLStorageModeShared);
    uint32_t *words = pointer(b), *seen = pointer(out);
    enum { Added = 64 };
    void (^add)(void) = ^{
        id<MTLCommandBuffer> cb = newCommands(queue);
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:work];
        [e setBuffer:b offset:0 atIndex:0];
        [e setBuffer:scratch offset:0 atIndex:1];
        dispatch1(e, Added);
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    };
    void (^check)(uint32_t, const char *) = ^(uint32_t want, const char *what) {
        id<MTLCommandBuffer> cb = newCommands(queue);
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:read];
        [e setBuffer:b offset:0 atIndex:0];
        [e setBuffer:out offset:0 atIndex:1];
        dispatch1(e, 1);
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        expect(seen[0], want, what, 0);
    };
    add();
    (void)b.gpuAddress;
    for (uint32_t k = 0; k < 4; ++k) {
        words[0] = 100 + k;
        check(100 + k, "rewritten by the CPU");
    }
    words[0] = 7;
    check(7, "last CPU value");
    add();
    expect(words[0], 7 + Added, "GPU write", 0);
    words[0] = 7;
    check(7, "CPU puts its value back");
}

// ---- 10. bytes (only by name) ---------------------------------------------
// Thousands of draws and hundreds of dependent dispatches, each with bytes of its own: what
// the renderer keeps and sends for them is read by every one. Some are 4 KiB, the most Metal
// takes in one binding, and some dispatches get two of those; some repeat earlier contents.
enum { BytesSide = 64, BytesDraws = BytesSide * BytesSide, BytesSteps = 300, ShortWords = 32, LongWords = 1024,
       Chain = 32 };
static void bytesFill(uint32_t *w, uint32_t words, uint32_t seed) {
    for (uint32_t i = 0; i < words; ++i) w[i] = mix32(seed, i);
}
static uint32_t bytesVertex(uint32_t *w, uint32_t frame, uint32_t d) {
    uint32_t words = d % 61 == 7 ? LongWords : ShortWords;
    bytesFill(w, words, mix32(frame, d));
    w[0] = d;
    w[1] = BytesSide;
    w[2] = words;
    return words;
}
// Eight draws in a row set the same fragment bytes, each time anew.
static void bytesFragment(uint32_t *w, uint32_t frame, uint32_t d) { bytesFill(w, ShortWords, mix32(~frame, d / 8)); }
// Every third step repeats one of two contents of earlier steps.
static simd_uint2 bytesStep(uint32_t *a, uint32_t *b, uint32_t frame, uint32_t k) {
    uint32_t words = k % 17 == 3 || k % 29 == 5 ? LongWords : ShortWords, seed = mix32(frame, k % 3 ? k : k % 2);
    bytesFill(a, words, seed);
    bytesFill(b, words, ~seed);
    return (simd_uint2){words, words};
}
static void bytesScenario(Context *x) {
    id<MTLDevice> device = x->device;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLRenderPipelineState> draw =
        render(x, @"flow_bytes_vertex", @"flow_bytes_fragment", MTLPixelFormatR32Uint, MTLPixelFormatInvalid, NO);
    id<MTLComputePipelineState> chain = compute(x, @"flow_bytes_chain");
    id<MTLTexture> image = makeTexture(device, MTLPixelFormatR32Uint, BytesSide, BytesSide,
                                       MTLTextureUsageRenderTarget, MTLStorageModePrivate);
    id<MTLBuffer> states[InFlight], copies[InFlight];
    uint32_t *state[InFlight], *copied[InFlight];
    for (unsigned s = 0; s < InFlight; ++s) {
        states[s] = makeBuffer(device, Chain * 4, MTLStorageModeShared);
        state[s] = pointer(states[s]);
        copies[s] = makeBuffer(device, BytesDraws * 4, MTLStorageModeShared);
        copied[s] = pointer(copies[s]);
    }
    static _Atomic uint64_t gpuNanos, checkCPU;
    atomic_store(&gpuNanos, 0);
    atomic_store(&checkCPU, 0);
    uint64_t encodeNanos = 0;
    struct rusage before, after;
    getrusage(RUSAGE_SELF, &before);
    printf("bytes     load: draws=%u dispatches=%u per frame\n", BytesDraws, BytesSteps);
    Frames *frames = [[Frames alloc] initWith:x budget:4];
    uint32_t f, count = 0;
    while ([frames more:&f]) @autoreleasepool {
        unsigned s = f % InFlight;
        ++count;
        dispatch_group_t group = [frames group];
        uint32_t a[LongWords], b[LongWords];
        for (uint32_t i = 0; i < Chain; ++i) state[s][i] = mix32(f, i);
        memset(copied[s], 0, BytesDraws * 4);
        uint64_t cpu = threadCPU();
        id<MTLCommandBuffer> cb = newCommands(queue);
        id<MTLRenderCommandEncoder> r = renderPass(cb, image, MTLLoadActionClear);
        [r setRenderPipelineState:draw];
        for (uint32_t d = 0; d < BytesDraws; ++d) {
            uint32_t words = bytesVertex(a, f, d);
            bytesFragment(b, f, d);
            [r setVertexBytes:a length:words * 4 atIndex:0];
            [r setFragmentBytes:b length:ShortWords * 4 atIndex:0];
            [r drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:1];
        }
        [r endEncoding];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:chain];
        [e setBuffer:states[s] offset:0 atIndex:0];
        for (uint32_t k = 0; k < BytesSteps; ++k) {
            simd_uint2 words = bytesStep(a, b, f, k);
            [e setBytes:a length:words.x * 4 atIndex:1];
            [e setBytes:b length:words.y * 4 atIndex:2];
            [e setBytes:&words length:sizeof words atIndex:3];
            dispatch1(e, Chain);
        }
        [e endEncoding];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(BytesSide, BytesSide, 1) toBuffer:copies[s] destinationOffset:0
       destinationBytesPerRow:BytesSide * 4 destinationBytesPerImage:BytesDraws * 4];
        [blit endEncoding];
        track(group, cb);
        dispatch_group_enter(group);
        [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
            atomic_fetch_add(&gpuNanos, (uint64_t)((done.GPUEndTime - done.GPUStartTime) * 1e9));
            dispatch_group_leave(group);
        }];
        [cb commit];
        encodeNanos += threadCPU() - cpu;
        const uint32_t *got = copied[s], *chained = state[s];
        uint32_t frame = f;
        [frames end:group check:^{
            uint32_t w[LongWords], u[LongWords], expected[Chain];
            uint64_t began = threadCPU();
            for (uint32_t d = 0; d < BytesDraws; ++d) {
                uint32_t words = bytesVertex(w, frame, d);
                uint32_t value = mix32(mix32(w[3], w[words / 2]), w[words - 1]);
                bytesFragment(w, frame, d);
                expect(got[d], mix32(value, mix32(w[0], w[31])), "pixel of the draw", d);
            }
            for (uint32_t i = 0; i < Chain; ++i) expected[i] = mix32(frame, i);
            for (uint32_t k = 0; k < BytesSteps; ++k) {
                simd_uint2 words = bytesStep(w, u, frame, k);
                for (uint32_t i = 0; i < Chain; ++i)
                    expected[i] = mix32(expected[i], mix32(w[i], mix32(w[words.x - 1 - i], u[words.y - 1 - i])));
            }
            for (uint32_t i = 0; i < Chain; ++i) expect(chained[i], expected[i], "word of the chain", i);
            atomic_fetch_add(&checkCPU, threadCPU() - began);
        }];
    }
    [frames drain];
    [frames report];
    getrusage(RUSAGE_SELF, &after);
    double process = (after.ru_utime.tv_sec - before.ru_utime.tv_sec + after.ru_stime.tv_sec - before.ru_stime.tv_sec) *
                         1e3 +
                     (after.ru_utime.tv_usec - before.ru_utime.tv_usec + after.ru_stime.tv_usec -
                      before.ru_stime.tv_usec) / 1e3;
    printf("bytes     gpu_ms_per_frame=%.2f encode_cpu_ms_per_frame=%.2f client_cpu_ms_per_frame=%.2f\n",
           atomic_load(&gpuNanos) / 1e6 / count, encodeNanos / 1e6 / count,
           (process - atomic_load(&checkCPU) / 1e6) / count);
}

// --------------------------------------------------------------------------
static int usage(void) {
    fprintf(stderr, "usage: flow --require-ready [--frames N] [--apple] [--pace HZ] [--present] [--weight K] "
                    "[--scenario ring|queues|alias|churn|readback|draw|error|twin|upgrade|bytes]\n");
    return 64;
}
int main(int argc, char **argv) {
    @autoreleasepool {
        setbuf(stdout, NULL);
        static const struct { const char *name; void (*run)(Context *); BOOL byDefault; } scenarios[] = {
            {"ring", ringScenario, YES},      {"queues", queuesScenario, YES},     {"alias", aliasScenario, YES},
            {"churn", churnScenario, YES},    {"readback", readbackScenario, YES}, {"draw", drawScenario, YES},
            {"error", errorScenario, NO},     {"twin", twinScenario, NO},
            {"upgrade", upgradeScenario, NO}, {"bytes", bytesScenario, NO},
        };
        enum { Count = sizeof scenarios / sizeof *scenarios };
        BOOL ready = NO, apple = NO, present = NO;
        const char *only = NULL;
        Context x = {.weight = 1};
        for (int i = 1; i < argc; ++i) {
            const char *a = argv[i];
            if (!strcmp(a, "--require-ready")) ready = YES;
            else if (!strcmp(a, "--apple")) apple = YES;
            else if (!strcmp(a, "--present")) present = YES;
            else if (i + 1 >= argc) return usage();
            else if (!strcmp(a, "--frames")) x.frames = (uint32_t)strtoul(argv[++i], NULL, 10);
            else if (!strcmp(a, "--pace")) x.pace = strtod(argv[++i], NULL);
            else if (!strcmp(a, "--weight")) x.weight = (uint32_t)strtoul(argv[++i], NULL, 10);
            else if (!strcmp(a, "--scenario")) only = argv[++i];
            else return usage();
        }
        if ((!ready && !apple) || x.frames == 1 || x.weight < 1 || x.weight > 32 || x.pace < 0) return usage();
        if (present) {
            fprintf(stderr, "flow: --present is not implemented. The asynchronous client owns RNMSetEvents and "
                            "does not expose texture handles or packets.\n");
            return 64;
        }
        unsigned chosen = 0;
        for (unsigned i = 0; i < Count; ++i)
            chosen += only ? !strcmp(only, scenarios[i].name) : scenarios[i].byDefault;
        if (!chosen) return usage();
        x.external = !apple;
        progress();
        // All waits have their own limit. This catches a call that never returns.
        dispatch_source_t watchdog = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                                            dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
        dispatch_source_set_timer(watchdog, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC,
                                  NSEC_PER_SEC / 4);
        dispatch_source_set_event_handler(watchdog, ^{
            if (nowNanos() > atomic_load(&progressAt) + StallSeconds * NSEC_PER_SEC)
                die(2, "timeout: no progress for %d s", StallSeconds);
        });
        dispatch_resume(watchdog);
        if (x.external) {
            if (!getenv("READY_NATIVE_GPU_FD") && !getenv("READY_NATIVE_LOCAL")) {
                fprintf(stderr, "flow: --require-ready without --apple needs the renderer channel\n");
                return 64;
            }
            need(RNMConnect(), "connect the renderer channel");
            x.device = RNMHostedDevice();
        } else
            x.device = MTLCreateSystemDefaultDevice();
        need(x.device && x.device.argumentBuffersSupport == MTLArgumentBuffersTier2, "get a tier 2 Metal device");
        NSString *dir = [@(argv[0]) stringByDeletingLastPathComponent];
        NSURL *url = [NSURL fileURLWithPath:[dir stringByAppendingPathComponent:@"Flow.metallib"]];
        NSError *error = nil;
        x.library = [x.device newLibraryWithURL:url error:&error];
        if (!x.library) fail("load Flow.metallib: %s", error.localizedDescription.UTF8String ?: "no error");
        printf("flow      device=%s route=%s\n", x.device.name.UTF8String, x.external ? "translator" : "Metal");
        uint64_t start = nowNanos();
        for (unsigned i = 0; i < Count; ++i) {
            if (only ? strcmp(only, scenarios[i].name) : !scenarios[i].byDefault) continue;
            @autoreleasepool {
                scenarioName = scenarios[i].name;
                atomic_store(&progressFrame, 0);
                progress();
                scenarios[i].run(&x);
            }
        }
        printf("flow      passed, total %.1f s\n", (nowNanos() - start) / 1e9);
    }
    return 0;
}
