// SPDX-License-Identifier: GPL-3.0-only
// Invoke the precompiled MIT MetalBench kernels directly, without running its app.
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <time.h>

enum { Width = 1280, Height = 720, Pixels = Width * Height, Tiles = 32, Samples = 3 };
static BOOL external;
static int32_t raysPerPixel = 1;
static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static id<MTLLibrary> library;
static NSString *output;
static void check(BOOL condition, NSString *operation, NSError *error) {
    if (condition) return;
    fprintf(stderr, "%s: %s\n", operation.UTF8String, error.localizedDescription.UTF8String ?: "failed");
    exit(2);
}
static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static double median(double *ms) {
    if (!isfinite(ms[0] + ms[1] + ms[2])) return NAN;
    return fmax(fmin(ms[0], ms[1]), fmin(fmax(ms[0], ms[1]), ms[2]));
}
static id<MTLComputePipelineState> kernel(NSString *name, int32_t scene) {
    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    [values setConstantValue:&scene type:MTLDataTypeInt atIndex:0];
    if (external) RNMRecordConstants(values, &scene, MTLDataTypeInt, NSMakeRange(0, 1));
    NSError *error = nil;
    id<MTLFunction> f = [library newFunctionWithName:name constantValues:values error:&error];
    check(f != nil, name, error);
    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:f error:&error];
    check(pipeline != nil, name, error);
    return pipeline;
}
static id<MTLTexture> texture(MTLPixelFormat format) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                 width:Width
                                                                                height:Height
                                                                             mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> image = [device newTextureWithDescriptor:d];
    check(image != nil, @"create texture", nil);
    return image;
}
static double finish(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    check(cb.status == MTLCommandBufferStatusCompleted, @"submit", cb.error);
    double start = cb.GPUStartTime, end = cb.GPUEndTime;
    return start > 0 && end > start ? (end - start) * 1000. : NAN;
}
static void reset(id<MTLTexture> image, id<MTLBuffer> zeros, NSUInteger stride) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b copyFromBuffer:zeros
               sourceOffset:0
          sourceBytesPerRow:stride
        sourceBytesPerImage:Height * stride
                 sourceSize:MTLSizeMake(Width, Height, 1)
                  toTexture:image
           destinationSlice:0
           destinationLevel:0
          destinationOrigin:MTLOriginMake(0, 0, 0)];
    [b endEncoding];
    finish(cb);
}
static double readback(id<MTLTexture> image, id<MTLBuffer> dest, NSUInteger stride) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b copyFromTexture:image
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(Width, Height, 1)
                        toBuffer:dest
               destinationOffset:0
          destinationBytesPerRow:stride
        destinationBytesPerImage:Height * stride];
    [b endEncoding];
    return finish(cb);
}
static double dispatchKernel(id<MTLComputePipelineState> pipeline, id<MTLTexture> first, id<MTLTexture> second,
                             id<MTLBuffer> time, id<MTLBuffer> rays, id<MTLBuffer> offset) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:pipeline];
    [c setTexture:first atIndex:0];
    if (second) [c setTexture:second atIndex:1];
    if (time) [c setBuffer:time offset:0 atIndex:0];
    if (rays) [c setBuffer:rays offset:0 atIndex:1];
    if (offset) [c setBuffer:offset offset:0 atIndex:2];
    [c dispatchThreadgroups:MTLSizeMake((offset ? Width / Tiles : Width) / 8, Height / 8, 1)
        threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [c endEncoding];
    return finish(cb);
}
static uint64_t validate(const uint8_t *pixels) {
    check(pixels != NULL, @"read BGRA", nil);
    unsigned low = 255, high = 0;
    uint64_t sum = 14695981039346656037ULL;
    for (unsigned i = 0; i < Pixels; i++) {
        const uint8_t *p = pixels + 4 * i;
        check(p[3] == 255, @"non-opaque or incomplete BGRA output", nil);
        unsigned luma = (p[0] + 2u * p[1] + p[2]) / 4;
        low = MIN(low, luma);
        high = MAX(high, luma);
        for (unsigned j = 0; j < 4; j++)
            sum = (sum ^ p[j]) * 1099511628211ULL;
    }
    check(high > low, @"flat output", nil);
    return sum;
}
static void run(BOOL forest) {
    NSString *name = forest ? @"Forest" : @"Glass";
    id<MTLComputePipelineState> trace = kernel(@"k", forest ? 1 : 0);
    id<MTLComputePipelineState> display = forest ? kernel(@"displayIntegrated", 1) : nil;
    const float clock = 0.25f;
    id<MTLBuffer> time = [device newBufferWithBytes:&clock length:sizeof clock options:MTLResourceStorageModeShared];
    id<MTLBuffer> rays = [device newBufferWithBytes:&raysPerPixel length:sizeof raysPerPixel options:MTLResourceStorageModeShared];
    id<MTLBuffer> offsets[Tiles] = {nil};
    for (unsigned i = 0; forest && i < Tiles; i++) {
        uint32_t xy[] = {i * (Width / Tiles), 0};
        offsets[i] = [device newBufferWithBytes:xy length:sizeof xy options:MTLResourceStorageModeShared];
        check(offsets[i] != nil, @"tile offset", nil);
    }
    id<MTLTexture> bgra = texture(MTLPixelFormatBGRA8Unorm);
    id<MTLTexture> accum = forest ? texture(MTLPixelFormatRGBA32Float) : nil;
    NSData *blank = [NSMutableData dataWithLength:Pixels * (forest ? 16 : 4)];
    id<MTLBuffer> zeros = [device newBufferWithBytes:blank.bytes
                                              length:blank.length
                                             options:MTLResourceStorageModeShared];
    id<MTLBuffer> result = [device newBufferWithLength:Pixels * 4 options:MTLResourceStorageModeShared];
    check(time && rays && zeros && result, @"create buffers", nil);
    double gpu[Samples], total[Samples], wall[Samples], copy[Samples], copyGPU[Samples];
    uint64_t checksum = 0;
    BOOL identical = YES;
    for (int sample = -1; sample < Samples; sample++)
        @autoreleasepool {
            reset(bgra, zeros, Width * 4);
            if (forest) reset(accum, zeros, Width * 16);
            double start = now(), work = 0, displayMS = 0;
            if (forest) {
                for (unsigned tile = 0; tile < Tiles; tile++)
                    work += dispatchKernel(trace, accum, accum, time, rays, offsets[tile]);
                displayMS = dispatchKernel(display, accum, bgra, nil, nil, nil);
            } else
                work = dispatchKernel(trace, bgra, nil, time, rays, nil);
            double end = now();
            double readGPU = readback(bgra, result, Width * 4);
            const uint8_t *pixels = result.contents;
            double readDone = now();
            uint64_t digest = validate(pixels);
            if (sample < 0) continue;
            if (sample && digest != checksum) identical = NO;
            checksum = digest;
            gpu[sample] = work;
            total[sample] = work + displayMS;
            wall[sample] = end - start;
            copy[sample] = readDone - end;
            copyGPU[sample] = readGPU;
        }
    if (forest) {
        // A missing or repeated tile can still produce opaque display output.
        id<MTLBuffer> coverage = [device newBufferWithLength:Pixels * 16 options:MTLResourceStorageModeShared];
        check(coverage != nil, @"coverage buffer", nil);
        readback(accum, coverage, Width * 16);
        const float *values = coverage.contents;
        check(values != NULL, @"read accumulation", nil);
        for (unsigned i = 0; i < Pixels; i++)
            check(values[4 * i + 3] == 1.f, @"incomplete or duplicate Forest tile", nil);
    }
    // Publish only the validated last sample, byte-for-byte, after checking coverage.
    NSError *error = nil;
    NSString *file = [output stringByAppendingPathComponent:[name stringByAppendingPathExtension:@"bgra"]];
    NSData *image = [NSData dataWithBytes:result.contents length:Pixels * 4];
    BOOL saved = [image writeToFile:file options:NSDataWritingWithoutOverwriting error:&error];
    check(saved, file, error);
    printf("%s tiles=%d traceGPUms=%.6f totalGPUms=%.6f wallMs=%.6f readbackGPUms=%.6f readbackWallMs=%.6f "
           "checksum=%016llx repeated=%d\n",
           name.UTF8String, forest ? Tiles : 1, median(gpu), median(total), median(wall), median(copyGPU), median(copy),
           checksum, identical);
}
int main(int argc, char **argv) {
    @autoreleasepool {
        setbuf(stdout, NULL);
        external = argc > 1 && !strcmp(argv[1], "--require-ready");
        if (argc == 5 + external && !strcmp(argv[argc-2], "--rays")) {
            const char *value = argv[argc-1];
            if (!strcmp(value, "8")) raysPerPixel = 8;
            else if (!strcmp(value, "16")) raysPerPixel = 16;
            else if (strcmp(value, "1")) return 64;
            argc -= 2;
        }
        if (argc != 3 + external || external != (getenv("READY_NATIVE_GPU_FD") != NULL)) {
            fprintf(stderr, "usage: Probe [--require-ready] MetalBench.app output-directory [--rays 1|8|16]\n");
            return 64;
        }
        NSString *file = [@(argv[1 + external]) stringByAppendingPathComponent:@"Contents/Resources/default.metallib"];
        output = @(argv[2 + external]);
        NSError *error = nil;
        BOOL created = [[NSFileManager defaultManager] createDirectoryAtPath:output
                                                 withIntermediateDirectories:YES
                                                                  attributes:nil
                                                                       error:&error];
        check(created, output, error);
        if (external) {
            check(RNMConnect(), @"Ready renderer channel", nil);
            device = RNMHostedDevice();
        } else
            device = MTLCreateSystemDefaultDevice();
        check(device != nil && (external || [device.name hasPrefix:@"Apple"]), @"Metal device", nil);
        queue = [device newCommandQueue];
        check(queue != nil, @"command queue", nil);
        library = [device newLibraryWithURL:[NSURL fileURLWithPath:file] error:&error];
        check(library != nil, @"default.metallib", error);
        printf("engine=%s device=%s size=%dx%d time=0.25 rays=%d warmup=1 samples=%d median=1\n",
               external ? "Ready" : "Apple", device.name.UTF8String, Width, Height, raysPerPixel, Samples);
        @autoreleasepool {
            run(NO);
        }
        @autoreleasepool {
            run(YES);
        }
        return 0;
    }
}
