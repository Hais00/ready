// SPDX-License-Identifier: GPL-3.0-only
// Ready offscreen benchmark. The launcher, hosting shim and game assets are
// intentionally absent so both paths measure the same encoded workload.
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <math.h>
#import <simd/simd.h>

typedef struct {
    simd_float3 pos, color;
} Vertex;
typedef struct {
    simd_float4x4 model, view, projection;
} Uniforms;
enum { kIters = 4096, kThreads = 262144, kGrid = 128, kWarmup = 2, kSamples = 31 };
static NSString *base;
static int errors;
static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static BOOL depth = YES;
static BOOL gpu;
static const char *triangleSource;
static void check(BOOL good, NSString *reason) {
    if (good)
        return;
    fprintf(stderr, "benchmark error: %s (%s)\n", reason.UTF8String, gpu ? RNMError() : "Apple Metal");
    exit(2);
}
static id<MTLLibrary> load(NSString *file) {
    NSError *error = nil;
    id<MTLLibrary> library =
        [device newLibraryWithURL:[NSURL fileURLWithPath:[base stringByAppendingPathComponent:file]]
                            error:&error];
    check(library != nil, error.localizedDescription ?: @"newLibraryWithURL");
    return library;
}
static uint64_t digest(const void *p, size_t n) {
    uint64_t v = 14695981039346656037ull;
    for (size_t i = 0; i < n; ++i)
        v = (v ^ ((const uint8_t *)p)[i]) * 1099511628211ull;
    return v;
}
static int compare(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}
typedef struct {
    double wall, gpu;
} Time;
typedef void (^Encode)(id<MTLCommandBuffer>, BOOL);
static Time measure(BOOL readback, Encode encode) {
    double elapsed[kSamples] = {0}, deviceTime[kSamples] = {0};
    for (int frame = -kWarmup; frame < kSamples; frame++)
        @autoreleasepool {
            CFTimeInterval start = CACurrentMediaTime();
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            check(cb != nil, @"Create commands");
            encode(cb, readback);
            [cb commit];
            [cb waitUntilCompleted];
            CFTimeInterval end = CACurrentMediaTime();
            check(cb.status == MTLCommandBufferStatusCompleted, cb.error.localizedDescription ?: @"Submit");
            if (frame < 0)
                continue;
            elapsed[frame] = (end - start) * 1000.0;
            deviceTime[frame] =
                cb.GPUEndTime > cb.GPUStartTime ? (cb.GPUEndTime - cb.GPUStartTime) * 1000.0 : NAN;
        }
    qsort(elapsed, kSamples, sizeof(double), compare);
    qsort(deviceTime, kSamples, sizeof(double), compare);
    return (Time){elapsed[kSamples / 2], deviceTime[kSamples / 2]};
}
static void metrics(Time off, Time on) {
    printf(" gpu_ms=%.6f wall_ms=%.6f gpu_with_blit_ms=%.6f wall_with_readback_ms=%.6f wall_per_s=%.3f "
           "readback_per_s=%.3f\n",
           off.gpu, off.wall, on.gpu, on.wall, 1000.0 / off.wall, 1000.0 / on.wall);
    fflush(stdout);
}
static float input(unsigned i) { return (float)(1 + i % 113) / 65536.0f; }
// Evaluate a scalar recurrence for each distinct input. The final chain
// depends on the first chain's new value, not its previous value.
static float reference(float v) {
    float terms[8] = {v, v + 1, v + 2, v + 3, v, v + 4, v + 5, v + 6};
    for (int i = 0; i < kIters; i++)
        for (int j = 0; j < 8; j++)
            terms[j] = fmaf(terms[j], v, terms[(j + 1) % 8]);
    float sum = 0;
    for (int j = 0; j < 8; j++)
        sum += terms[j];
    return sum;
}
static void compute(void) {
    id<MTLLibrary> library = load(@"fp32.metallib");
    id<MTLFunction> kernel = [library newFunctionWithName:@"fp32_flops"];
    check(kernel != nil, @"Missing FP32 function");
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:kernel error:&error];
    check(pipeline != nil, error.localizedDescription ?: @"Compute pipeline");
    size_t n = kThreads * 4;
    float *inputs = malloc(n);
    for (unsigned i = 0; i < kThreads; i++)
        inputs[i] = input(i);
    id<MTLBuffer> src = [device newBufferWithBytes:inputs length:n options:MTLResourceStorageModeShared];
    free(inputs);
    id<MTLBuffer> out = [device newBufferWithLength:n options:MTLResourceStorageModeShared];
    id<MTLBuffer> read = [device newBufferWithLength:n options:MTLResourceStorageModeShared];
    check(src && out && read, @"FP32 buffers");
    const float *mapped = read.contents;
    check(mapped != NULL, @"Map readback");
    NSUInteger threads = MIN(256, pipeline.maxTotalThreadsPerThreadgroup);
    check(threads && kThreads % threads == 0, @"Dispatch dimensions");
    Encode run = ^(id<MTLCommandBuffer> cb, BOOL copy) {
        id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:src offset:0 atIndex:0];
        [encoder setBuffer:out offset:0 atIndex:1];
        [encoder dispatchThreads:MTLSizeMake(kThreads, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(threads, 1, 1)];
        [encoder endEncoding];
        if (copy) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:out sourceOffset:0 toBuffer:read destinationOffset:0 size:n];
            [blit endEncoding];
        }
    };
    Time off = measure(NO, run), on = measure(YES, run);
    float ref[113];
    for (unsigned i = 0; i < 113; i++)
        ref[i] = reference(input(i));
    double maxAbs = 0, maxRel = 0;
    unsigned mismatch = 0;
    for (unsigned i = 0; i < kThreads; i++) {
        double delta = fabs((double)mapped[i] - ref[i % 113]);
        double relative = delta / fabs(ref[i % 113]);
        if (!isfinite(mapped[i]) || relative > 1e-4)
            mismatch++;
        maxAbs = fmax(delta, maxAbs);
        maxRel = fmax(relative, maxRel);
    }
    if (mismatch)
        errors++;
    double ops = (double)kIters * kThreads * 16;
    printf("fp32_flops threads=%d iters=%d input=i%%113+1_over_65536 block=%lu mismatches=%u max_abs=%g "
           "max_rel=%g checksum=%016llx gpu_tflops=%.4f wall_tflops=%.4f",
           kThreads, kIters, (unsigned long)threads, mismatch, maxAbs, maxRel, digest(mapped, n),
           ops / off.gpu / 1e9, ops / off.wall / 1e9);
    metrics(off, on);
}
static Vertex point(unsigned x, unsigned y) {
    float u = (float)x / kGrid, v = (float)y / kGrid;
    return (Vertex){{2 * u - 1, 1 - 2 * v, 0.5f}, {u, v, 0.25f}};
}
static void draw(unsigned w, unsigned h, BOOL indexed) {
    id<MTLLibrary> library = load(@"triangle.metallib");
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    BOOL builtin = [library.functionNames containsObject:@"ready_grid"];
    d.vertexFunction = [library newFunctionWithName:builtin ? @"ready_grid" : @"vertexShader"];
    d.fragmentFunction = [library newFunctionWithName:builtin ? @"ready_sample" : @"fragmentShader"];
    triangleSource = builtin ? "Ready" : "ctsilva";
    check(d.vertexFunction && d.fragmentFunction, @"Load triangle shaders");
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    if (depth)
        d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    // Both vertex-ID kernels fetch position and color through buffer(0).
    // Only the separate sampling fixture consumes hardware vertex attributes.
    NSError *error = nil;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
    check(pipeline != nil, error.localizedDescription ?: @"Render pipeline");
    MTLTextureDescriptor *tex =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:w
                                                          height:h
                                                       mipmapped:NO];
    tex.storageMode = MTLStorageModePrivate;
    tex.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [device newTextureWithDescriptor:tex];
    check(target != nil, @"Color target");
    tex.pixelFormat = MTLPixelFormatDepth32Float;
    id<MTLTexture> z = depth ? [device newTextureWithDescriptor:tex] : nil;
    check(!depth || z != nil, @"Depth target");
    MTLDepthStencilDescriptor *desc = [MTLDepthStencilDescriptor new];
    desc.depthCompareFunction = MTLCompareFunctionLess;
    desc.depthWriteEnabled = YES;
    id<MTLDepthStencilState> state = depth ? [device newDepthStencilStateWithDescriptor:desc] : nil;
    check(!depth || state != nil, @"Depth stencil state");
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
    if (depth) {
        pass.depthAttachment.texture = z;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionDontCare;
        pass.depthAttachment.clearDepth = 1;
    }
    unsigned nv = 0, ni = 0;
    Vertex *vertices = calloc(kGrid * kGrid * 6, sizeof(Vertex));
    uint32_t *indices = calloc(kGrid * (2 * (kGrid + 1) + 2), 4);
    if (indexed) {
        for (unsigned y = 0; y <= kGrid; y++)
            for (unsigned x = 0; x <= kGrid; x++)
                vertices[nv++] = point(x, y);
        for (unsigned y = 0; y < kGrid; y++) {
            if (y) {
                indices[ni] = indices[ni - 1];
                ni++;
                indices[ni++] = y * (kGrid + 1);
            }
            for (unsigned x = 0; x <= kGrid; x++) {
                indices[ni++] = y * (kGrid + 1) + x;
                indices[ni++] = (y + 1) * (kGrid + 1) + x;
            }
        }
    } else
        for (unsigned y = 0; y < kGrid; y++)
            for (unsigned x = 0; x < kGrid; x++) {
                vertices[nv++] = point(x, y);
                vertices[nv++] = point(x, y + 1);
                vertices[nv++] = point(x + 1, y);
                vertices[nv++] = point(x + 1, y);
                vertices[nv++] = point(x, y + 1);
                vertices[nv++] = point(x + 1, y + 1);
            }
    id<MTLBuffer> v = [device newBufferWithBytes:vertices
                                          length:nv * sizeof(Vertex)
                                         options:MTLResourceStorageModeShared];
    id<MTLBuffer> idx = indexed ? [device newBufferWithBytes:indices
                                                      length:ni * 4
                                                     options:MTLResourceStorageModeShared]
                                : nil;
    free(vertices);
    free(indices);
    simd_float4x4 m = matrix_identity_float4x4;
    Uniforms u = {m, m, m};
    id<MTLBuffer> uniforms = [device newBufferWithBytes:&u
                                                 length:sizeof(u)
                                                options:MTLResourceStorageModeShared];
    size_t n = (size_t)w * h * 4;
    id<MTLBuffer> read = [device newBufferWithLength:n options:MTLResourceStorageModeShared];
    check(v && (!indexed || idx) && uniforms && read, @"Draw buffers");
    const uint8_t *mapped = read.contents;
    check(mapped != NULL, @"Map pixels");
    Encode run = ^(id<MTLCommandBuffer> cb, BOOL copy) {
        id<MTLRenderCommandEncoder> cmd = [cb renderCommandEncoderWithDescriptor:pass];
        [cmd setRenderPipelineState:pipeline];
        if (depth)
            [cmd setDepthStencilState:state];
        [cmd setTriangleFillMode:MTLTriangleFillModeFill];
        [cmd setVertexBuffer:v offset:0 atIndex:0];
        [cmd setVertexBuffer:uniforms offset:0 atIndex:1];
        if (indexed)
            [cmd drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip
                            indexCount:ni
                             indexType:MTLIndexTypeUInt32
                           indexBuffer:idx
                     indexBufferOffset:0];
        else
            [cmd drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:nv];
        [cmd endEncoding];
        if (copy) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromTexture:target
                             sourceSlice:0
                             sourceLevel:0
                            sourceOrigin:MTLOriginMake(0, 0, 0)
                              sourceSize:MTLSizeMake(w, h, 1)
                                toBuffer:read
                       destinationOffset:0
                  destinationBytesPerRow:w * 4
                destinationBytesPerImage:n];
            [blit endEncoding];
        }
    };
    Time off = measure(NO, run), on = measure(YES, run);
    unsigned mismatches = 0, maximum = 0;
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++) {
            const uint8_t *px = mapped + (y * w + x) * 4;
            int expected[4] = {64, (int)lround((y + 0.5) * 255 / h), (int)lround((x + 0.5) * 255 / w), 255};
            unsigned delta = 0;
            for (unsigned i = 0; i < 4; i++)
                delta = MAX(delta, abs((int)px[i] - expected[i]));
            maximum = MAX(delta, maximum);
            if (delta > 1)
                mismatches++;
        }
    if (mismatches)
        errors++;
    printf("%s %ux%u shader=%s depth=%d triangles=%d pixels=%u mismatches=%u max_abs=%u checksum=%016llx",
           indexed ? "drawIndexed" : "draw", w, h, triangleSource, depth, kGrid * kGrid * 2, w * h,
           mismatches, maximum, digest(mapped, n));
    metrics(off, on);
}
int main(int argc, char **argv) {
    @autoreleasepool {
        base = [[[NSProcessInfo processInfo] arguments][0] stringByDeletingLastPathComponent];
        if (!base.length)
            base = NSFileManager.defaultManager.currentDirectoryPath;
        gpu = (getenv("READY_NATIVE_GPU_FD") || getenv("READY_NATIVE_LOCAL"));
        BOOL fp32 = YES, render = YES, indexed = YES, direct = YES;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--require-ready")) {
                if (!gpu) {
                    fprintf(stderr, "Expected Ready renderer session on inherited descriptor 3\n");
                    return 64;
                }
            } else if (!strcmp(argv[i], "--no-depth"))
                depth = NO;
            else if (!strcmp(argv[i], "--compute"))
                render = NO;
            else if (!strcmp(argv[i], "--render"))
                fp32 = NO;
            else if (!strcmp(argv[i], "--indexed"))
                direct = NO;
            else if (!strcmp(argv[i], "--direct"))
                indexed = NO;
            else
                return 64;
        }
        if ((!fp32 && !render) || (render && !indexed && !direct))
            return 64;
        if (gpu) {
            check(RNMConnect(), @"Connect GPU");
            device = RNMHostedDevice();
        } else
            device = MTLCreateSystemDefaultDevice();
        check(device != nil, @"No device");
        queue = [device newCommandQueue];
        check(queue != nil, @"Create queue");
        printf("bench engine=%s device=%s warmup=%d samples=%d median=1\n", gpu ? "Ready" : "Apple",
               device.name.UTF8String, kWarmup, kSamples);
        fflush(stdout);
        if (fp32)
            @autoreleasepool {
                compute();
            }
        if (render)
            for (int scale = 2; scale <= 3; scale++) {
                if (direct)
                    @autoreleasepool {
                        draw(scale * 640, scale * 360, NO);
                    }
                if (indexed)
                    @autoreleasepool {
                        draw(scale * 640, scale * 360, YES);
                    }
            }
        return errors ? 3 : 0;
    }
}
