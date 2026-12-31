// SPDX-License-Identifier: GPL-3.0-only
// CPU cost of encoding, over the recording transport of CommandTests.m: no GPU,
// no renderer. It also replays what was recorded into the state each draw and
// dispatch sees. Two builds of the client that print the same digest for the
// same calls gave the renderer the same work, whichever records they left out.
//   encode            time the calls on 1 and on 8 threads
//   encode --digest   print the replayed state of a fixed set of calls
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"
#import <Foundation/Foundation.h>
#include <assert.h>
#include <pthread.h>
#include <time.h>

extern void (*RNMTestObserve)(const RNMCommand *, size_t, const void *, size_t);
void RNMTestSession(void);

// ---- Replay -------------------------------------------------------------
typedef struct {
    uint64_t pipeline, depth, stencil, cull, winding, fill, bias, clip, blend, viewport, scissor;
    uint64_t buffers[3][31], textures[3][128], samplers[3][16];
} State;
static State state;
static uint64_t digest = UINT64_C(0xcbf29ce484222325), recorded, executed;
static uint64_t mix(uint64_t h, const void *bytes, size_t length) {
    const uint8_t *p = bytes;
    for (size_t i = 0; i < length; ++i) h = (h ^ p[i]) * UINT64_C(0x100000001b3);
    return h;
}
static uint64_t value(const RNMCommand *c) { return mix(UINT64_C(0xcbf29ce484222325), c, sizeof *c); }
static void replay(const RNMCommand *commands, size_t count, const void *data, size_t size) {
    const uint8_t *blob = data;
    recorded += count;
    for (size_t i = 0; i < count; ++i) {
        const RNMCommand *c = &commands[i];
        const uint64_t *a = c->args;
        switch (c->op) {
        case RNMPipeline: state.pipeline = value(c); break;
        case RNMSetDepthState:
        case RNMSetDepthStencil: state.depth = value(c); break;
        case RNMStencilReference: state.stencil = value(c); break;
        case RNMSetCullMode: state.cull = value(c); break;
        case RNMSetWinding: state.winding = value(c); break;
        case RNMSetFillMode: state.fill = value(c); break;
        case RNMDepthBias: state.bias = value(c); break;
        case RNMDepthClip: state.clip = value(c); break;
        case RNMSetBlendColor: state.blend = value(c); break;
        case RNMViewport: state.viewport = value(c); break;
        case RNMScissor: state.scissor = value(c); break;
        case RNMViewports:
            assert(a[0] + a[1] * 48 <= size);
            state.viewport = mix(value(&(RNMCommand){.op = c->op, .args = {0, a[1]}}), blob + a[0], a[1] * 48);
            break;
        case RNMScissors:
            assert(a[0] + a[1] * 32 <= size);
            state.scissor = mix(value(&(RNMCommand){.op = c->op, .args = {0, a[1]}}), blob + a[0], a[1] * 32);
            break;
        case RNMBuffer: state.buffers[c->flags][a[0]] = value(c); break;
        case RNMBytes: {
            assert(a[1] + a[2] <= size);
            const RNMCommand header = {c->op, c->flags, {a[0], 0, a[2], a[3]}};
            state.buffers[c->flags][a[0]] = mix(value(&header), blob + a[1], a[2]);
            break;
        }
        case RNMTexture: state.textures[c->flags][a[0]] = value(c); break;
        case RNMSamplerState: state.samplers[c->flags][a[0]] = value(c); break;
        case RNMDispatch:
        case RNMDraw:
        case RNMDrawIndexed:
        case RNMDispatchIndirect:
        case RNMDrawIndirect:
        case RNMDrawIndexedIndirect:
            executed++;
            digest = mix(digest, c, sizeof *c);
            digest = mix(digest, &state, sizeof state);
            break;
        default:
            // Everything else is never left out: it counts in order.
            if (c->op == RNMBeginRender || c->op == RNMBeginAttachments || c->op == RNMBeginCompute ||
                c->op == RNMBeginBlit || c->op == RNMEndEncoding)
                memset(&state, 0, sizeof state);
            if (c->op == RNMBarrierResources) {
                assert(a[0] + a[1] * 8 <= size);
                digest = mix(digest, blob + a[0], a[1] * 8);
                digest = mix(digest, a + 1, 9 * sizeof *a);
            } else {
                digest = mix(digest, c, sizeof *c);
            }
        }
    }
}
static void discard(const RNMCommand *commands, size_t count, const void *data, size_t size) {
    (void)commands;
    (void)data;
    (void)size;
    recorded += count; // the submission queue is serial
}

// ---- Scene --------------------------------------------------------------
enum { Heaps = 3, HeapMembers = 4000, Textures = 64, Used = 40, Passes = 10, DrawsPerPass = 700,
       ComputeEncoders = 2, Dispatches = 120, Threads = 8 };
static id<MTLDevice> device;
static id<MTLRenderPipelineState> renderPipelines[2];
static id<MTLComputePipelineState> computePipeline;
static id<MTLDepthStencilState> depthStates[2];
static id<MTLHeap> heaps[Heaps];
static NSMutableArray<id<MTLBuffer>> *members;
// The bound ones, so that the threads share no reference count of the test's.
static __unsafe_unretained id<MTLBuffer> bound[64];
static id<MTLBuffer> vertices, constants, material, indices;
static id<MTLTexture> textures[Textures], target;
static id<MTLSamplerState> samplers[2];
static MTLRenderPassDescriptor *pass;

static id<MTLBuffer> buffer(NSUInteger length) {
    id<MTLBuffer> result = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
    assert(result && result.contents);
    return result;
}
static void build(void) {
    device = RNMHostedDevice();
    NSError *error = nil;
    dispatch_data_t data = dispatch_data_create("MTLB", 4, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id<MTLLibrary> library = [device newLibraryWithData:data error:&error];
    MTLRenderPipelineDescriptor *render = [MTLRenderPipelineDescriptor new];
    render.vertexFunction = [library newFunctionWithName:@"vertex"];
    render.fragmentFunction = [library newFunctionWithName:@"fragment"];
    render.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    render.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    for (unsigned i = 0; i < 2; ++i) {
        renderPipelines[i] = [device newRenderPipelineStateWithDescriptor:render error:&error];
        assert(renderPipelines[i]);
        MTLDepthStencilDescriptor *depth = [MTLDepthStencilDescriptor new];
        depth.depthCompareFunction = i ? MTLCompareFunctionLess : MTLCompareFunctionAlways;
        depthStates[i] = [device newDepthStencilStateWithDescriptor:depth];
        MTLSamplerDescriptor *sampler = [MTLSamplerDescriptor new];
        sampler.magFilter = MTLSamplerMinMagFilterLinear;
        sampler.sAddressMode = MTLSamplerAddressModeRepeat;
        sampler.lodMaxClamp = 1; // the one sampler this transport accepts
        samplers[i] = [device newSamplerStateWithDescriptor:sampler];
        assert(depthStates[i] && samplers[i]);
    }
    computePipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"kernel"]
                                                            error:&error];
    assert(computePipeline);
    MTLHeapDescriptor *descriptor = [MTLHeapDescriptor new];
    descriptor.size = HeapMembers * 4096;
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.type = MTLHeapTypeAutomatic;
    members = [NSMutableArray new];
    for (unsigned i = 0; i < Heaps; ++i) heaps[i] = [device newHeapWithDescriptor:descriptor];
    for (unsigned i = 0; i < HeapMembers; ++i) {
        id<MTLBuffer> member = [heaps[i % Heaps] newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        assert(member);
        [members addObject:member];
        if (i < 64) bound[i] = member;
    }
    vertices = buffer(1 << 20);
    constants = buffer(1 << 20);
    material = buffer(1 << 20);
    indices = buffer(1 << 16);
    MTLTextureDescriptor *color = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:64
                                                                                  height:64
                                                                               mipmapped:NO];
    color.storageMode = MTLStorageModePrivate;
    for (unsigned i = 0; i < Textures; ++i) textures[i] = [device newTextureWithDescriptor:color];
    color.usage = MTLTextureUsageRenderTarget;
    target = [device newTextureWithDescriptor:color];
    assert(textures[Textures - 1] && target);
    pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
}

static void declare(id<MTLRenderCommandEncoder> e) {
    for (unsigned i = 0; i < Heaps; ++i) [e useHeap:heaps[i]];
    for (unsigned i = 0; i < Used; ++i)
        [e useResource:i % 2 ? (id<MTLResource>)textures[i] : (id<MTLResource>)bound[i]
                 usage:MTLResourceUsageRead];
}
static void frame(id<MTLCommandBuffer> commands) {
    const float transform[4] = {1, 2, 3, 4};
    for (unsigned p = 0; p < Passes; ++p) {
        id<MTLRenderCommandEncoder> e = [commands renderCommandEncoderWithDescriptor:pass];
        declare(e);
        [e setVertexBuffer:vertices offset:0 atIndex:0];
        [e setVertexBuffer:constants offset:0 atIndex:1];
        [e setFragmentBuffer:material offset:0 atIndex:0];
        for (unsigned d = 0; d < DrawsPerPass; ++d) {
            if (!(d % 8)) {
                [e setRenderPipelineState:renderPipelines[d / 8 % 2]];
                [e setDepthStencilState:depthStates[d / 8 % 2]];
            }
            [e setVertexBufferOffset:d * 64 atIndex:0];
            [e setVertexBufferOffset:d * 256 atIndex:1];
            [e setFragmentBuffer:material offset:d * 16 atIndex:0];
            [e setVertexBytes:transform length:sizeof transform atIndex:2];
            if (!(d % 3)) [e setFragmentTexture:textures[d / 3 % Textures] atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                          indexCount:36
                           indexType:MTLIndexTypeUInt16
                         indexBuffer:indices
                   indexBufferOffset:0];
        }
        [e endEncoding];
    }
    for (unsigned n = 0; n < ComputeEncoders; ++n) {
        id<MTLComputeCommandEncoder> c = [commands computeCommandEncoder];
        [c setComputePipelineState:computePipeline];
        for (unsigned d = 0; d < Dispatches; ++d) {
            for (unsigned i = 0; i < 6; ++i)
                [c setBuffer:bound[(d + i) % 64] offset:i * 16 atIndex:i];
            for (unsigned i = 0; i < 4; ++i) [c setTexture:textures[(d / 4 + i) % Textures] atIndex:i];
            [c dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        }
        [c endEncoding];
    }
}

// Every kind of state, mostly set again to what it already is, with the
// changes in between that must make it be sent again.
static void mixture(id<MTLCommandQueue> queue, uint32_t seed) {
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLEvent> event = [device newEvent];
    __block uint32_t random = seed;
    unsigned (^pick)(unsigned) = ^unsigned(unsigned n) {
        random = random * 1664525u + 1013904223u;
        return (random >> 16) % n;
    };
    const float bytes[2][4] = {{1, 2, 3, 4}, {5, 6, 7, 8}};
    const float colors[2] = {0, 1};
    for (unsigned encoders = 0; encoders < 12; ++encoders) {
        if (encoders % 3 == 2) {
            id<MTLComputeCommandEncoder> c = [commands computeCommandEncoder];
            [c setComputePipelineState:computePipeline];
            for (unsigned n = 0; n < 600; ++n) {
                const unsigned i = pick(3);
                switch (pick(8)) {
                case 0: [c setBuffer:pick(5) ? members[pick(3)] : nil offset:pick(2) * 16 atIndex:i]; break;
                case 1: [c setBytes:bytes[pick(2)] length:16 atIndex:i]; break;
                case 2: [c setBuffer:vertices offset:pick(2) * 16 atIndex:i];
                        [c setBufferOffset:pick(3) * 16 atIndex:i]; break;
                case 3: [c setTexture:pick(5) ? textures[pick(3)] : nil atIndex:i]; break;
                case 4: [c setSamplerState:pick(5) ? samplers[pick(2)] : nil atIndex:i]; break;
                case 5: [c setComputePipelineState:computePipeline]; break;
                case 6: [c useHeap:heaps[pick(Heaps)]]; break;
                default: [c dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                }
            }
            [c endEncoding];
            [commands encodeSignalEvent:event value:encoders];
            continue;
        }
        id<MTLRenderCommandEncoder> e = [commands renderCommandEncoderWithDescriptor:pass];
        for (unsigned n = 0; n < 900; ++n) {
            const unsigned i = pick(3);
            switch (pick(19)) {
            case 0: [e setRenderPipelineState:renderPipelines[pick(2)]]; break;
            case 1: [e setDepthStencilState:pick(4) ? depthStates[pick(2)] : nil]; break;
            case 2: [e setStencilReferenceValue:pick(2)]; break;
            case 3: [e setCullMode:pick(3)]; break;
            case 4: [e setFrontFacingWinding:pick(2)]; [e setTriangleFillMode:pick(2)]; break;
            case 5: [e setDepthBias:colors[pick(2)] slopeScale:0 clamp:0]; [e setDepthClipMode:pick(2)]; break;
            case 6: [e setBlendColorRed:colors[pick(2)] green:0 blue:0 alpha:1]; break;
            case 7: [e setViewport:(MTLViewport){0, 0, 32 + 32 * pick(2), 64, 0, 1}]; break;
            case 8: {
                const MTLViewport views[2] = {{0, 0, 32 + 32 * pick(2), 64, 0, 1}, {0, 0, 16, 16, 0, 1}};
                [e setViewports:views count:1 + pick(2)];
                break;
            }
            case 9: [e setScissorRect:(MTLScissorRect){0, 0, 32 + 32 * pick(2), 64}]; break;
            case 10: {
                const MTLScissorRect rects[2] = {{0, 0, 32 + 32 * pick(2), 64}, {0, 0, 16, 16}};
                [e setScissorRects:rects count:1 + pick(2)];
                break;
            }
            case 11: [e setVertexBuffer:pick(5) ? members[pick(3)] : nil offset:pick(2) * 16 atIndex:i]; break;
            case 12: [e setVertexBytes:bytes[pick(2)] length:16 atIndex:i]; break;
            case 13: [e setFragmentBuffer:material offset:pick(2) * 16 atIndex:i];
                     [e setFragmentBufferOffset:pick(3) * 16 atIndex:i]; break;
            case 14: [e setFragmentTexture:pick(5) ? textures[pick(3)] : nil atIndex:i]; break;
            case 15: [e setVertexTexture:textures[pick(3)] atIndex:126 + pick(2)]; break;
            case 16: [e setFragmentSamplerState:pick(5) ? samplers[pick(2)] : nil atIndex:i];
                     [e setVertexSamplerState:samplers[pick(2)] atIndex:15]; break;
            case 17: [e useResource:members[pick(8)] usage:MTLResourceUsageRead]; break;
            default: [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
        }
        [e endEncoding];
    }
    [commands commit];
    [commands waitUntilCompleted];
    assert(!commands.error);
}

// ---- Timing -------------------------------------------------------------
static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9; }
typedef struct {
    const char *name;
    void (^run)(id<MTLRenderCommandEncoder>, id<MTLComputeCommandEncoder>, unsigned);
    bool compute;
    unsigned calls; // per iteration
} Kind;
enum { Iterations = 50000, Rounds = 7, MaxKinds = 24 };
static Kind kinds[MaxKinds];
static unsigned kindCount;

static void add(const char *name, bool compute, unsigned calls,
                void (^run)(id<MTLRenderCommandEncoder>, id<MTLComputeCommandEncoder>, unsigned)) {
    assert(kindCount < MaxKinds);
    kinds[kindCount++] = (Kind){name, [run copy], compute, calls};
}
static void describe(void) {
    static const float transform[4] = {1, 2, 3, 4};
#define RENDER(name, calls, ...) add(name, false, calls, ^(id<MTLRenderCommandEncoder> e, \
    id<MTLComputeCommandEncoder> c, unsigned i) { (void)c; (void)i; __VA_ARGS__ })
#define COMPUTE(name, calls, ...) add(name, true, calls, ^(id<MTLRenderCommandEncoder> e, \
    id<MTLComputeCommandEncoder> c, unsigned i) { (void)e; (void)i; __VA_ARGS__ })
    RENDER("setVertexBufferOffset", 1, [e setVertexBufferOffset:(i % 4096) * 64 atIndex:0];);
    RENDER("setFragmentBuffer (new offset)", 1, [e setFragmentBuffer:material offset:(i % 4096) * 16 atIndex:0];);
    RENDER("setFragmentBuffer (same)", 1, [e setFragmentBuffer:material offset:0 atIndex:0];);
    RENDER("setVertexBytes 16", 1, [e setVertexBytes:transform length:sizeof transform atIndex:2];);
    RENDER("setFragmentTexture", 1, [e setFragmentTexture:textures[i % 8] atIndex:0];);
    RENDER("setFragmentSamplerState", 1, [e setFragmentSamplerState:samplers[i % 2] atIndex:0];);
    RENDER("setRenderPipelineState", 1, [e setRenderPipelineState:renderPipelines[i % 2]];);
    RENDER("setDepthStencilState", 1, [e setDepthStencilState:depthStates[i % 2]];);
    RENDER("setCullMode (same)", 1, [e setCullMode:MTLCullModeBack];);
    RENDER("drawIndexedPrimitives", 1, [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36
        indexType:MTLIndexTypeUInt16 indexBuffer:indices indexBufferOffset:0];);
    RENDER("useResource", 1, [e useResource:bound[i % Used] usage:MTLResourceUsageRead];);
    RENDER("useHeap (again)", 1, [e useHeap:heaps[i % Heaps]];);
    COMPUTE("compute setBuffer", 1, [c setBuffer:bound[i % 64] offset:16 atIndex:i % 6];);
    COMPUTE("compute setBufferOffset", 1, [c setBufferOffset:(i % 256) * 16 atIndex:0];);
    COMPUTE("dispatchThreadgroups", 1,
            [c dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];);
}

// Starts the threads' timed parts together.
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t all;
    unsigned waiting, size, turn;
} Barrier;
static void meet(Barrier *barrier) {
    pthread_mutex_lock(&barrier->lock);
    const unsigned turn = barrier->turn;
    if (++barrier->waiting == barrier->size) {
        barrier->waiting = 0;
        barrier->turn++;
        pthread_cond_broadcast(&barrier->all);
    } else {
        while (turn == barrier->turn) pthread_cond_wait(&barrier->all, &barrier->lock);
    }
    pthread_mutex_unlock(&barrier->lock);
}
typedef struct {
    id<MTLCommandQueue> __unsafe_unretained queue;
    Barrier *barrier;
    double seconds[MaxKinds], encode, commit;
} Worker;
static void *work(void *argument) {
    Worker *worker = argument;
    for (unsigned k = 0; k < kindCount; ++k) @autoreleasepool {
        const Kind *kind = &kinds[k];
        double best = 1e9;
        for (unsigned round = 0; round < Rounds; ++round) @autoreleasepool {
            id<MTLCommandBuffer> commands = [worker->queue commandBuffer];
            id<MTLRenderCommandEncoder> e = nil;
            id<MTLComputeCommandEncoder> c = nil;
            if (kind->compute) {
                c = [commands computeCommandEncoder];
                [c setComputePipelineState:computePipeline];
                [c setBuffer:vertices offset:0 atIndex:0];
            } else {
                e = [commands renderCommandEncoderWithDescriptor:pass];
                declare(e);
                [e setRenderPipelineState:renderPipelines[0]];
                [e setVertexBuffer:vertices offset:0 atIndex:0];
                [e setFragmentBuffer:material offset:0 atIndex:0];
            }
            meet(worker->barrier);
            const double start = now();
            for (unsigned i = 0; i < Iterations; ++i) kind->run(e, c, i);
            best = MIN(best, now() - start);
            [e endEncoding];
            [c endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            assert(!commands.error);
        }
        worker->seconds[k] = best;
    }
    double encode = 1e9, commit = 1e9;
    for (unsigned round = 0; round < 3 * Rounds; ++round) @autoreleasepool {
        id<MTLCommandBuffer> commands = [worker->queue commandBuffer];
        meet(worker->barrier);
        const double start = now();
        frame(commands);
        const double encoded = now();
        [commands commit];
        [commands waitUntilCompleted];
        assert(!commands.error);
        encode = MIN(encode, encoded - start);
        commit = MIN(commit, now() - encoded);
    }
    worker->encode = encode;
    worker->commit = commit;
    return NULL;
}
static void measure(unsigned threads) {
    Worker workers[Threads];
    pthread_t ids[Threads];
    Barrier barrier = {.lock = PTHREAD_MUTEX_INITIALIZER, .all = PTHREAD_COND_INITIALIZER, .size = threads};
    NSMutableArray<id<MTLCommandQueue>> *queues = [NSMutableArray new];
    for (unsigned t = 0; t < threads; ++t) {
        [queues addObject:[device newCommandQueue]];
        workers[t] = (Worker){.queue = queues[t], .barrier = &barrier};
        assert(!pthread_create(&ids[t], NULL, work, &workers[t]));
    }
    for (unsigned t = 0; t < threads; ++t) assert(!pthread_join(ids[t], NULL));
    printf("\n%u thread%s, mean over threads of each thread's best round\n", threads, threads > 1 ? "s" : "");
    for (unsigned k = 0; k < kindCount; ++k) {
        double sum = 0;
        for (unsigned t = 0; t < threads; ++t) sum += workers[t].seconds[k];
        printf("  %-32s %7.1f ns\n", kinds[k].name, sum / threads / Iterations / kinds[k].calls * 1e9);
    }
    double encode = 0, commit = 0;
    for (unsigned t = 0; t < threads; ++t) {
        encode += workers[t].encode;
        commit += workers[t].commit;
    }
    printf("  frame of %u draws and %u dispatches: encode %.3f ms, commit to completion %.3f ms\n",
           Passes * DrawsPerPass, ComputeEncoders * Dispatches, encode / threads * 1e3, commit / threads * 1e3);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        RNMTestSession();
        build();
        if (argc > 1 && !strcmp(argv[1], "--digest")) {
            RNMTestObserve = replay;
            id<MTLCommandQueue> queue = [device newCommandQueue];
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            frame(commands);
            [commands commit];
            [commands waitUntilCompleted];
            assert(!commands.error);
            printf("frame: digest %016llx, %llu draws and dispatches, %llu records\n", digest, executed, recorded);
            for (uint32_t seed = 1; seed <= 32; ++seed) @autoreleasepool { mixture(queue, seed); }
            printf("frame and mixtures: digest %016llx, %llu draws and dispatches, %llu records\n", digest,
                   executed, recorded);
            return 0;
        }
        RNMTestObserve = discard;
        describe();
        measure(1);
        measure(Threads);
    }
    return 0;
}
