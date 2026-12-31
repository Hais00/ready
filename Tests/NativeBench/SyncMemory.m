// SPDX-License-Identifier: GPL-3.0-only
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { Dispatches = 96, Lanes = 512, Group = 64, Steps = 32, Warm = 4, MaxSamples = 40 };
enum { SharedPlain, SharedBarrier, PrivatePlain, PrivateBarrier, VariantCount };
enum { GPU, EncodeCPU, CommitCPU, CommitWall, MetricCount };
static const char *const variantNames[] = {
    "shared-plain", "shared-barrier", "private-plain", "private-barrier",
};
static const char *const metricNames[] = {"gpu", "encode_cpu", "commit_cpu", "commit_wall"};

typedef struct { uint32_t mask, seed, steps; } Parameters;
typedef struct { double value[MetricCount]; } Sample;

// Ready's own shim distinguishes a transport-mapped Shared buffer from a staged fallback.
@protocol ReadyMappedBuffer <MTLBuffer>
- (BOOL)direct;
@end

static void require(BOOL ok, const char *message) {
    if (!ok) {
        fprintf(stderr, "syncmemory: %s\n", message);
        exit(1);
    }
}

static uint32_t mixWord(uint32_t value) {
    value ^= value >> 16;
    value *= UINT32_C(0x7feb352d);
    value ^= value >> 15;
    value *= UINT32_C(0x846ca68b);
    return value ^ (value >> 16);
}

static uint32_t seed(unsigned dispatch) {
    return mixWord(dispatch + UINT32_C(0x6a09e667));
}

static void fillInput(uint32_t *words, uint32_t count) {
    uint32_t mask = count - 1;
    for (uint32_t i = 0; i < count; ++i) {
        // Odd multiplication and right-xor permute the masked index space.
        uint32_t next = (i ^ (i >> 7)) * UINT32_C(0x9e3779b1) & mask;
        next = (next ^ (next >> 9)) * UINT32_C(0x85ebca77) & mask;
        words[i] = (mixWord(i ^ UINT32_C(0x3c6ef372)) & ~mask) | next;
    }
}

static void reference(const uint32_t *input, uint32_t mask, uint32_t *output, uint32_t *poison) {
    for (unsigned j = 0; j < Dispatches; ++j) {
        for (unsigned lane = 0; lane < Lanes; ++lane) {
            uint32_t digest = mixWord(lane ^ seed(j));
            uint32_t at = digest & mask;
            for (unsigned step = 0; step < Steps; ++step) {
                uint32_t word = input[at];
                digest = (digest ^ word) * UINT32_C(16777619);
                at = word & mask;
            }
            output[j * Lanes + lane] = digest;
            poison[j * Lanes + lane] = ~digest;
        }
    }
}

static void waitComplete(id<MTLCommandBuffer> commands) {
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted || commands.error) {
        NSLog(@"syncmemory command failed (status %lu): %@", (unsigned long)commands.status, commands.error);
        exit(1);
    }
}

static void copyInput(id<MTLCommandQueue> queue, id<MTLBuffer> source, id<MTLBuffer> destination) {
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    require(blit != nil, "could not encode input staging");
    [blit copyFromBuffer:source sourceOffset:0 toBuffer:destination destinationOffset:0 size:source.length];
    [blit endEncoding];
    [commands commit];
    waitComplete(commands);
}

static void moveOutput(id<MTLCommandQueue> queue, NSArray<id<MTLBuffer>> *outputs,
                       id<MTLBuffer> staging, bool reset) {
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    require(blit != nil, "could not encode output verification copy");
    for (unsigned j = 0; j < Dispatches; ++j) {
        NSUInteger offset = j * Lanes * sizeof(uint32_t);
        NSUInteger length = Lanes * sizeof(uint32_t);
        if (reset) {
            [blit copyFromBuffer:staging sourceOffset:offset toBuffer:outputs[j] destinationOffset:0 size:length];
        } else {
            [blit copyFromBuffer:outputs[j] sourceOffset:0 toBuffer:staging destinationOffset:offset size:length];
        }
    }
    [blit endEncoding];
    [commands commit];
    waitComplete(commands);
}

static Sample finishSample(id<MTLCommandBuffer> commands, uint64_t encodeStart, bool timed) {
    uint64_t endEncode = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    uint64_t waitStart = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    [commands commit];
    uint64_t endCommit = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    waitComplete(commands);
    uint64_t done = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

    double gpuStart = commands.GPUStartTime, gpuEnd = commands.GPUEndTime;
    if (timed)
        require(isfinite(gpuStart) && isfinite(gpuEnd) && gpuStart > 0 && gpuEnd > gpuStart,
                "command has no valid GPU timing");
    return (Sample){{(gpuEnd - gpuStart) * 1000.0, (endEncode - encodeStart) / 1e6,
                     (endCommit - endEncode) / 1e6, (done - waitStart) / 1e6}};
}

static Sample dispatches(id<MTLCommandQueue> queue, id<MTLComputePipelineState> pipeline,
                         id<MTLBuffer> input, NSArray<id<MTLBuffer>> *outputs,
                         uint32_t mask, bool barriers, bool timed) {
    uint64_t encodeStart = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
    require(encoder != nil, "could not create concurrent compute encoder");
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:input offset:0 atIndex:0];
    for (unsigned j = 0; j < Dispatches; ++j) {
        Parameters p = {mask, seed(j), Steps};
        [encoder setBuffer:outputs[j] offset:0 atIndex:1];
        [encoder setBytes:&p length:sizeof p atIndex:2];
        [encoder dispatchThreadgroups:MTLSizeMake(Lanes / Group, 1, 1)
                 threadsPerThreadgroup:MTLSizeMake(Group, 1, 1)];
        if (barriers && j + 1 != Dispatches)
            [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];
    }
    [encoder endEncoding];
    return finishSample(commands, encodeStart, timed);
}

static int order(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double quantile(const double *sorted, unsigned n, double fraction) {
    double position = (n - 1) * fraction;
    unsigned low = (unsigned)position;
    unsigned high = low + 1 < n ? low + 1 : low;
    return sorted[low] + (sorted[high] - sorted[low]) * (position - low);
}

static void report(const char *label, unsigned n, const Sample *measures) {
    printf("syncmemory %s n=%u", label, n);
    for (unsigned m = 0; m < MetricCount; ++m) {
        double sorted[MaxSamples];
        for (unsigned i = 0; i < n; ++i)
            sorted[i] = measures[i].value[m];
        qsort(sorted, n, sizeof *sorted, order);
        printf(" %s_ms_median=%.6f %s_ms_p95=%.6f", metricNames[m], quantile(sorted, n, .5),
               metricNames[m], quantile(sorted, n, .95));
    }
    putchar('\n');
}

static void deltas(unsigned n, Sample measures[VariantCount][MaxSamples]) {
    const struct { const char *label; int positive, negative; } pairs[] = {
        {"barriers_on_shared", SharedBarrier, SharedPlain},
        {"barriers_on_private", PrivateBarrier, PrivatePlain},
        {"shared_minus_private_plain", SharedPlain, PrivatePlain},
        {"shared_minus_private_barrier", SharedBarrier, PrivateBarrier},
    };
    Sample delta[MaxSamples];
    for (unsigned p = 0; p < sizeof pairs / sizeof *pairs; ++p) {
        for (unsigned i = 0; i < n; ++i)
            for (unsigned m = 0; m < MetricCount; ++m)
                delta[i].value[m] = measures[pairs[p].positive][i].value[m] -
                                    measures[pairs[p].negative][i].value[m];
        report(pairs[p].label, n, delta);
    }
    for (unsigned i = 0; i < n; ++i)
        for (unsigned m = 0; m < MetricCount; ++m)
            delta[i].value[m] = (measures[SharedBarrier][i].value[m] - measures[SharedPlain][i].value[m]) -
                                (measures[PrivateBarrier][i].value[m] - measures[PrivatePlain][i].value[m]);
    report("memory_barrier_interaction", n, delta);
}

static void runWorkset(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLComputePipelineState> pipeline,
                       unsigned kib, unsigned samples, int selected) {
    NSUInteger bytes = kib * 1024u, outputBytes = Dispatches * Lanes * sizeof(uint32_t);
    uint32_t words = (uint32_t)(bytes / sizeof(uint32_t));
    NSMutableData *source = [NSMutableData dataWithLength:bytes];
    NSMutableData *want = [NSMutableData dataWithLength:outputBytes];
    NSMutableData *poison = [NSMutableData dataWithLength:outputBytes];
    require(source && want && poison, "could not allocate reference arrays");
    fillInput(source.mutableBytes, words);
    reference(source.bytes, words - 1, want.mutableBytes, poison.mutableBytes);

    id<MTLBuffer> shared = [device newBufferWithBytes:source.bytes length:bytes options:MTLResourceStorageModeShared];
    require(shared && shared.storageMode == MTLStorageModeShared &&
            [shared respondsToSelector:@selector(direct)] && [(id<ReadyMappedBuffer>)shared direct],
            "Shared input did not obtain a direct Ready mapping");
    id<MTLBuffer> privateInput = [device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    require(privateInput && privateInput.storageMode == MTLStorageModePrivate, "could not allocate Private input");
    copyInput(queue, shared, privateInput);

    NSMutableArray<id<MTLBuffer>> *outputs = [NSMutableArray arrayWithCapacity:Dispatches];
    for (unsigned j = 0; j < Dispatches; ++j) {
        id<MTLBuffer> out = [device newBufferWithLength:Lanes * sizeof(uint32_t) options:MTLResourceStorageModePrivate];
        require(out != nil, "could not allocate distinct Private outputs");
        [outputs addObject:out];
    }

    printf("syncmemory workset_kib=%u dispatches_per_cb=%u lanes=%u dependent_reads_per_lane=%u"
           " logical_read_bytes=%" PRIu64 " logical_write_bytes=%lu shared_direct=1 twin_negotiated=%d\n",
           kib, (unsigned)Dispatches, (unsigned)Lanes, (unsigned)Steps, (uint64_t)Dispatches * Lanes * Steps * sizeof(uint32_t),
           (unsigned long)outputBytes, RNMTwinSupported());
    fflush(stdout);
    // Across four rounds each variant takes every position and follows every other variant once.
    static const unsigned orderByRound[VariantCount][VariantCount] = {
        {SharedPlain, SharedBarrier, PrivateBarrier, PrivatePlain},
        {SharedBarrier, PrivatePlain, SharedPlain, PrivateBarrier},
        {PrivatePlain, PrivateBarrier, SharedBarrier, SharedPlain},
        {PrivateBarrier, SharedPlain, PrivatePlain, SharedBarrier},
    };
    Sample measures[VariantCount][MaxSamples];
    for (unsigned i = 0; i < Warm + samples; ++i) {
        for (unsigned k = 0; k < VariantCount; ++k) {
            unsigned variant = orderByRound[i % VariantCount][k];
            if (selected >= 0 && variant != (unsigned)selected)
                continue;
            @autoreleasepool {
                id<MTLBuffer> input = variant >= PrivatePlain ? privateInput : shared;
                bool barrier = (variant & 1u) != 0;
                Sample measured = dispatches(queue, pipeline, input, outputs, words - 1, barrier, i >= Warm);
                if (i >= Warm)
                    measures[variant][i - Warm] = measured;
            }
        }
    }

    id<MTLBuffer> reset = [device newBufferWithBytes:poison.bytes length:outputBytes
                                            options:MTLResourceStorageModeShared];
    id<MTLBuffer> readback = [device newBufferWithLength:outputBytes options:MTLResourceStorageModeShared];
    require(reset && readback && readback.contents, "could not stage verification buffers");
    for (unsigned variant = 0; variant < VariantCount; ++variant) {
        if (selected >= 0 && variant != (unsigned)selected)
            continue;
        @autoreleasepool {
            id<MTLBuffer> input = variant >= PrivatePlain ? privateInput : shared;
            bool barrier = (variant & 1u) != 0;
            moveOutput(queue, outputs, reset, true);
            dispatches(queue, pipeline, input, outputs, words - 1, barrier, false);
            moveOutput(queue, outputs, readback, false);
            const uint32_t *have = readback.contents, *expected = want.bytes;
            for (unsigned i = 0; i < Dispatches * Lanes; ++i) {
                if (have[i] != expected[i]) {
                    fprintf(stderr, "syncmemory %s: dispatch %u lane %u has %08" PRIx32 ", want %08" PRIx32 "\n",
                            variantNames[variant], i / Lanes, i % Lanes, have[i], expected[i]);
                    exit(1);
                }
            }
            printf("syncmemory %s verified_words=%u requested_barriers_per_cb=%u\n",
                   variantNames[variant], (unsigned)(Dispatches * Lanes), barrier ? Dispatches - 1u : 0u);
            report(variantNames[variant], samples, measures[variant]);
        }
    }
    if (selected < 0)
        deltas(samples, measures);
    fflush(stdout);
}


enum { ReuseDispatches = 512, GuardWords = 16, Guard = GuardWords * sizeof(uint32_t),
       StateWords = Lanes + 2 * GuardWords, StateBytes = StateWords * sizeof(uint32_t),
       SnapshotA = Guard, SnapshotB = Guard + StateBytes + Guard, SnapshotBytes = SnapshotB + StateBytes + Guard,
       SnapshotGuard = 0xAD };
typedef struct { uint32_t multiplier, increment, laneSalt; } ReuseParameters;

static void resetReuse(id<MTLCommandQueue> queue, id<MTLBuffer> staging,
                       id<MTLBuffer> a, id<MTLBuffer> b, id<MTLBuffer> snapshot) {
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    require(blit != nil, "could not encode descriptor reuse reset");
    [blit copyFromBuffer:staging sourceOffset:0 toBuffer:a destinationOffset:0 size:StateBytes];
    [blit copyFromBuffer:staging sourceOffset:StateBytes toBuffer:b destinationOffset:0 size:StateBytes];
    [blit fillBuffer:snapshot range:NSMakeRange(0, SnapshotBytes) value:SnapshotGuard];
    [blit endEncoding];
    [commands commit];
    waitComplete(commands);
}

static Sample reuseCommands(id<MTLCommandQueue> queue, id<MTLComputePipelineState> pipeline,
                            id<MTLBuffer> parameters, id<MTLBuffer> a, id<MTLBuffer> b,
                            id<MTLBuffer> snapshot, bool timed) {
    uint64_t encodeStart = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    // Serial dispatches order each write before the next dispatch reads that buffer.
    id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoder];
    require(compute != nil, "could not encode descriptor reuse dispatches");
    [compute setComputePipelineState:pipeline];
    [compute setBuffer:parameters offset:0 atIndex:2];
    for (unsigned j = 0; j < ReuseDispatches; ++j) {
        id<MTLBuffer> source = (j & 1u) ? b : a;
        id<MTLBuffer> destination = (j & 1u) ? a : b;
        [compute setBuffer:source offset:Guard atIndex:0];
        [compute setBuffer:destination offset:Guard atIndex:1];
        [compute dispatchThreadgroups:MTLSizeMake(Lanes / Group, 1, 1)
               threadsPerThreadgroup:MTLSizeMake(Group, 1, 1)];
    }
    [compute endEncoding];

    id<MTLBlitCommandEncoder> tail = [commands blitCommandEncoder];
    require(tail != nil, "could not encode the terminal buffer copies");
    [tail copyFromBuffer:a sourceOffset:0 toBuffer:snapshot destinationOffset:SnapshotA size:StateBytes];
    [tail copyFromBuffer:b sourceOffset:0 toBuffer:snapshot destinationOffset:SnapshotB size:StateBytes];
    [tail endEncoding];
    return finishSample(commands, encodeStart, timed);
}

static void reuseReference(uint32_t *initial, void *snapshot, ReuseParameters p) {
    uint32_t final[2][StateWords];
    for (unsigned i = 0; i < StateWords; ++i) {
        uint32_t word = mixWord(i ^ UINT32_C(0xe7037ed1));
        initial[i] = final[0][i] = word;
        initial[StateWords + i] = final[1][i] = ~word;
    }
    for (unsigned j = 0; j < ReuseDispatches; ++j) {
        const uint32_t *source = final[j & 1u] + GuardWords;
        uint32_t *destination = final[(j & 1u) ^ 1u] + GuardWords;
        for (unsigned lane = 0; lane < Lanes; ++lane)
            destination[lane] = (destination[lane] + source[lane] * p.multiplier + p.increment)
                                ^ (lane * p.laneSalt);
    }
    memset(snapshot, SnapshotGuard, SnapshotBytes);
    memcpy((uint8_t *)snapshot + SnapshotA, final[0], StateBytes);
    memcpy((uint8_t *)snapshot + SnapshotB, final[1], StateBytes);
}

static void runReuse(id<MTLDevice> device, id<MTLCommandQueue> queue,
                     id<MTLComputePipelineState> pipeline, unsigned samples) {
    const ReuseParameters constants = {UINT32_C(0x9e3779b1), UINT32_C(0x7f4a7c15), UINT32_C(0x85ebca77)};
    uint32_t initial[2 * StateWords];
    uint8_t expected[SnapshotBytes];
    reuseReference(initial, expected, constants);
    id<MTLBuffer> initialStage = [device newBufferWithBytes:initial length:sizeof initial
                                                   options:MTLResourceStorageModeShared];
    id<MTLBuffer> parameterStage = [device newBufferWithBytes:&constants length:sizeof constants
                                                     options:MTLResourceStorageModeShared];
    id<MTLBuffer> parameters = [device newBufferWithLength:sizeof constants options:MTLResourceStorageModePrivate];
    id<MTLBuffer> a = [device newBufferWithLength:StateBytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> b = [device newBufferWithLength:StateBytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> snapshot = [device newBufferWithLength:SnapshotBytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> check = [device newBufferWithLength:SnapshotBytes options:MTLResourceStorageModeShared];
    require(initialStage && parameterStage && parameters && a && b && snapshot && check && check.contents,
            "could not allocate descriptor reuse buffers");
    copyInput(queue, parameterStage, parameters);
    printf("syncmemory reuse dispatches_per_cb=%u lanes=%u binding_tuples=2 initial_words_per_buffer=%u"
           " terminal_copies_per_cb=2 terminal_copy_bytes=%u\n",
           (unsigned)ReuseDispatches, (unsigned)Lanes, (unsigned)StateWords, (unsigned)(2 * StateBytes));
    Sample measures[MaxSamples];
    for (unsigned i = 0; i < Warm + samples; ++i) {
        @autoreleasepool {
            resetReuse(queue, initialStage, a, b, snapshot);
            Sample sample = reuseCommands(queue, pipeline, parameters, a, b, snapshot, i >= Warm);
            copyInput(queue, snapshot, check);
            const uint8_t *have = check.contents;
            for (unsigned offset = 0; offset < (unsigned)SnapshotBytes; ++offset) {
                if (have[offset] != expected[offset]) {
                    fprintf(stderr, "syncmemory reuse: trial %u snapshot byte %u has %02x, want %02x\n",
                            i, offset, (unsigned)have[offset], (unsigned)expected[offset]);
                    exit(1);
                }
            }
            if (i >= Warm)
                measures[i - Warm] = sample;
        }
    }
    printf("syncmemory reuse verified_trials=%u bytes_per_trial=%u guards=ok\n",
           Warm + samples, (unsigned)SnapshotBytes);
    report("reuse", samples, measures);
    fflush(stdout);
}

static unsigned optionNumber(const char *argument, unsigned minimum, unsigned maximum) {
    char *end = NULL;
    errno = 0;
    unsigned long number = strtoul(argument, &end, 10);
    require(!errno && end != argument && !*end && number >= minimum && number <= maximum,
            "numeric option out of range");
    return (unsigned)number;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        unsigned kib = 0, samples = 16;
        int selected = -1;
        bool required = false, reuse = false;
        for (int i = 1; i < argc; ++i) {
            if (!strcmp(argv[i], "--require-ready")) {
                required = true;
            } else if (!strcmp(argv[i], "--reuse")) {
                reuse = true;
            } else if (i + 1 < argc && !strcmp(argv[i], "--kib")) {
                kib = optionNumber(argv[++i], 4, 65536);
                require((kib & (kib - 1)) == 0, "--kib must be a power of two");
            } else if (i + 1 < argc && !strcmp(argv[i], "--samples")) {
                samples = optionNumber(argv[++i], 5, MaxSamples);
            } else if (i + 1 < argc && !strcmp(argv[i], "--case")) {
                const char *name = argv[++i];
                selected = -1;
                for (unsigned v = 0; v < VariantCount; ++v)
                    if (!strcmp(name, variantNames[v])) selected = (int)v;
                require(selected >= 0, "unknown --case");
            } else {
                require(NO, "usage: syncmemory --require-ready [--kib POWER_OF_TWO] [--samples N]"
                            " [--case shared-plain|shared-barrier|private-plain|private-barrier] [--reuse]");
            }
        }
        require(!reuse || (kib == 0 && selected < 0), "--reuse cannot be combined with --kib or --case");
        require(required && RNMConnect() && RNMAsyncSupported(), "the Ready asynchronous renderer is required");
        id<MTLDevice> device = RNMHostedDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSString *dir = [NSProcessInfo.processInfo.arguments[0] stringByDeletingLastPathComponent];
        NSURL *url = [NSURL fileURLWithPath:[dir stringByAppendingPathComponent:@"SyncMemory.metallib"]];
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithURL:url error:&error];
        if (!library) { NSLog(@"%@", error); return 1; }
        id<MTLFunction> function = [library newFunctionWithName:reuse ? @"sync_memory_reuse" : @"sync_memory_chase"];
        require(queue && function, "could not create queue or find the fixture kernel");
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:function error:&error];
        if (!pipeline) { NSLog(@"%@", error); return 1; }
        require(pipeline.maxTotalThreadsPerThreadgroup >= Group, "device cannot run the fixed threadgroup size");
        if (reuse) {
            runReuse(device, queue, pipeline, samples);
        } else if (kib) {
            runWorkset(device, queue, pipeline, kib, samples, selected);
        } else {
            @autoreleasepool { runWorkset(device, queue, pipeline, 32, samples, selected); }
            @autoreleasepool { runWorkset(device, queue, pipeline, 32768, samples, selected); }
        }
        return 0;
    }
}
