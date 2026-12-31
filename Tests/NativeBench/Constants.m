// SPDX-License-Identifier: GPL-3.0-only
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

enum { Lanes = 32 };
static id<MTLDevice> device;
static id<MTLLibrary> library;
static id<MTLCommandQueue> queue;
static BOOL external;

static void check(BOOL condition, NSString *reason) {
    if (condition) return;
    fprintf(stderr, "function constants: %s\n", reason.UTF8String);
    exit(2);
}

// The standalone test doesn't load the game shim. On the external route
// call its typed public-setter adapter explicitly, with the very same bytes.
static void put(MTLFunctionConstantValues *values, const void *bytes, MTLDataType type, NSRange indices) {
    if (indices.length == 1)
        [values setConstantValue:bytes type:type atIndex:indices.location];
    else
        [values setConstantValues:bytes type:type withRange:indices];
    if (external) RNMRecordConstants(values, bytes, type, indices);
}
static id<MTLFunction> make(NSString *name, MTLFunctionConstantValues *values) {
    NSError *error = nil;
    id<MTLFunction> f = [library newFunctionWithName:name constantValues:values error:&error];
    check(f != nil, error.localizedDescription ?: name);
    return f;
}
static void run(id<MTLFunction> function, int variant, BOOL withBias, int (^expected)(int lane)) {
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:function error:&error];
    check(pipeline != nil, error.localizedDescription ?: @"pipeline");
    id<MTLBuffer> output = [device newBufferWithLength:Lanes * sizeof(int32_t) options:MTLResourceStorageModeShared];
    check(output != nil, @"create output");
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:output offset:0 atIndex:0];
    if (withBias) {
        int32_t bias = 123;
        [encoder setBytes:&bias length:sizeof bias atIndex:1];
    }
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(Lanes, 1, 1)];
    [encoder endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    check(cb.status == MTLCommandBufferStatusCompleted, cb.error.localizedDescription ?: @"submission");
    const int32_t *values = output.contents;
    check(values != NULL, @"read output");
    for (int lane = 0; lane < Lanes; lane++) {
        if (values[lane] != expected(lane)) {
            fprintf(stderr, "%s[%i]=%i expected %i\n", function.name.UTF8String, lane, values[lane], expected(lane));
            exit(3);
        }
    }
    printf("kernel=%s variant=%d checked=%d first=%d last=%d\n", function.name.UTF8String, variant, Lanes, values[0],
           values[Lanes - 1]);
}
static void variants(void) {
    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    int32_t n = 3;
    put(values, &n, MTLDataTypeInt, NSMakeRange(0, 1));
    id<MTLFunction> active = make(@"ready_variant", values);
    MTLFunctionConstantValues *copy = [values copy];
    if (external) RNMCopyConstants(values, copy);
    n = -2;
    put(copy, &n, MTLDataTypeInt, NSMakeRange(0, 1));
    id<MTLFunction> negative = make(@"ready_variant", copy);
    [values reset];
    if (external) RNMResetConstants(values);
    n = 0;
    put(values, &n, MTLDataTypeInt, NSMakeRange(0, 1));
    id<MTLFunction> inactive = make(@"ready_variant", values);
    // Pipeline creation occurs after all mutations to the original values.
    run(active, 3, YES, ^int(int i) {
        return i * 4 + 123;
    });
    run(negative, -2, NO, ^int(int i) {
        return -i;
    });
    run(inactive, 0, NO, ^int(int i) {
        return i;
    });
}
static void mixed(void) {
    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    int32_t mode = -9;
    uint32_t pair[2] = {5, 7};
    bool invert = true;
    float factor = 0.5f;
    put(values, &factor, MTLDataTypeFloat, NSMakeRange(4, 1));
    put(values, pair, MTLDataTypeUInt, NSMakeRange(1, 2));
    put(values, &mode, MTLDataTypeInt, NSMakeRange(0, 1));
    put(values, &invert, MTLDataTypeBool, NSMakeRange(3, 1));
    run(make(@"ready_mix", values), mode, NO, ^int(int i) {
        return -9 - (i + 5) * 7 / 2;
    });
}
static void unused(void) {
    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    int32_t n = 3;
    put(values, &n, MTLDataTypeInt, NSMakeRange(0, 1));
    run(make(@"ready_independent", values), n, NO, ^int(int i) {
        return 17 + i;
    });
}
int main(int argc, char **argv) {
    @autoreleasepool {
        setbuf(stdout, NULL);
        external = (getenv("READY_NATIVE_GPU_FD") || getenv("READY_NATIVE_LOCAL"));
        unsigned cases = 0;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--require-ready")) {
                if (!external) return 64;
            } else if (!strcmp(argv[i], "--index"))
                cases |= 1;
            else if (!strcmp(argv[i], "--mixed"))
                cases |= 2;
            else if (!strcmp(argv[i], "--unused"))
                cases |= 4;
            else
                return 64;
        }
        if (!cases) cases = 7;
        if (external) {
            check(RNMConnect(), @"Ready renderer channel");
            device = RNMHostedDevice();
        } else
            device = MTLCreateSystemDefaultDevice();
        check(device != nil, @"device");
        queue = [device newCommandQueue];
        check(queue != nil, @"queue");
        NSString *base = [[[NSProcessInfo processInfo] arguments][0] stringByDeletingLastPathComponent];
        NSURL *url = [NSURL fileURLWithPath:[base stringByAppendingPathComponent:@"Constants.metallib"]];
        NSError *error = nil;
        library = [device newLibraryWithURL:url error:&error];
        check(library != nil, error.localizedDescription ?: @"library");
        printf("constants engine=%s device=%s\n", external ? "Ready" : "Apple", device.name.UTF8String);
        if (cases & 1) variants();
        if (cases & 2) mixed();
        if (cases & 4) unused();
        return 0;
    }
}
