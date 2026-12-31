// What a draw and a dispatch cost by the number of buffer slots and by how vertices are fetched.
// Every result is checked: each draw covers one pixel and each dispatch writes one value.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"
enum { Side = 84, Draws = Side * Side, Blocks = 4096, Block = 256, Runs = 16, Warm = 8 };
typedef struct { float p[4], c[4]; } In;
static int failed;
// The CPU's wait from commit to completion of the last command buffer: beside the GPU's time,
// which a driver may not measure for every encoder.
static double waited;
static double median(double *v, int n) {
    qsort_b(v, n, sizeof *v, ^int(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; });
    return v[n / 2];
}
static double submit(id<MTLCommandBuffer> b) {
    const double from = CACurrentMediaTime();
    [b commit]; [b waitUntilCompleted];
    waited = (CACurrentMediaTime() - from) * 1e3;
    if (b.error) { NSLog(@"%@", b.error); failed = 1; }
    return (b.GPUEndTime - b.GPUStartTime) * 1e3;
}
static id<MTLBuffer> privately(id<MTLDevice> d, id<MTLCommandQueue> q, const void *bytes, NSUInteger size) {
    id<MTLBuffer> from = [d newBufferWithBytes:bytes length:size options:MTLResourceStorageModeShared];
    id<MTLBuffer> to = [d newBufferWithLength:size options:MTLResourceStorageModePrivate];
    id<MTLCommandBuffer> b = [q commandBuffer]; id<MTLBlitCommandEncoder> n = [b blitCommandEncoder];
    [n copyFromBuffer:from sourceOffset:0 toBuffer:to destinationOffset:0 size:size]; [n endEncoding]; submit(b);
    return to;
}
// The constant block slot s of draw j reads, and what its two float4s hold in every channel.
static NSUInteger block(int j, int s) { return (NSUInteger)(j * 7 + s * 577) % Blocks; }
static float held(NSUInteger k, int word) { return (float)((k * 3 + word) % 61); }

int main(void) { @autoreleasepool {
    if (!RNMConnect()) return 1;
    id<MTLDevice> d = RNMHostedDevice(); id<MTLCommandQueue> q = [d newCommandQueue]; NSError *e = nil;
    NSString *dir = [NSProcessInfo.processInfo.arguments[0] stringByDeletingLastPathComponent];
    id<MTLLibrary> l = [d newLibraryWithURL:[NSURL fileURLWithPath:[dir stringByAppendingPathComponent:@"Crossings.metallib"]] error:&e];
    if (!l) { NSLog(@"%@", e); return 1; }

    float *constants = calloc(Blocks, Block);
    for (int k = 0; k < Blocks; ++k) for (int w = 0; w < 2; ++w) for (int c = 0; c < 4; ++c) constants[k * Block / 4 + w * 4 + c] = held(k, w);
    In *vertices = calloc(Draws * 3, sizeof(In));
    for (int j = 0; j < Draws; ++j) for (int i = 0; i < 3; ++i) {
        // A triangle over the centre of pixel j and no other.
        const float dx[3] = {0.1f, 1.3f, 0.1f}, dy[3] = {0.1f, 0.1f, 1.3f};
        In *v = &vertices[j * 3 + i];
        v->p[0] = ((j % Side) + dx[i]) / Side * 2 - 1; v->p[1] = 1 - ((j / Side) + dy[i]) / Side * 2; v->p[3] = 1;
        v->c[0] = j % 251; v->c[1] = j / 251; v->c[2] = 1; v->c[3] = 2;
    }
    id<MTLBuffer> data = privately(d, q, constants, (NSUInteger)Blocks * Block);
    id<MTLBuffer> mesh = privately(d, q, vertices, Draws * 3 * sizeof(In));

    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:Side height:Side mipmapped:NO];
    x.storageMode = MTLStorageModePrivate; x.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [d newTextureWithDescriptor:x];
    id<MTLBuffer> back = [d newBufferWithLength:Draws * 16 options:MTLResourceStorageModeShared];

    MTLVertexDescriptor *layout = [MTLVertexDescriptor new];
    layout.attributes[0].format = layout.attributes[1].format = MTLVertexFormatFloat4;
    layout.attributes[1].offset = 16; layout.attributes[0].bufferIndex = layout.attributes[1].bufferIndex = 30;
    layout.layouts[30].stride = sizeof(In);

    // name, functions, slots, vertex input, whether each draw binds another vertex offset
    const struct { const char *name; NSString *v, *f; int slots, fetch, moves, strides; } draws[] = {
        {"draws, 2 slots a stage", @"v2", @"f2", 2, 0, 1, 0},
        {"draws, 12 slots a stage", @"v12", @"f12", 12, 0, 1, 0},
        {"vertex descriptor, another offset each draw", @"vfetch", @"fplain", 0, 1, 1, 0},
        {"vertex descriptor, one offset", @"vfetch", @"fplain", 0, 1, 0, 0},
        {"vertex descriptor, stride set at the bind", @"vfetch", @"fplain", 0, 1, 1, 1},
        {"address in the shader, another offset each draw", @"vpull", @"fplain", 0, 0, 1, 0},
        {"address in the shader, one offset", @"vpull", @"fplain", 0, 0, 0, 0},
    };
    // Whatever fetches the vertices, a function may read their buffer behind the bind offset.
    {
        MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
        r.vertexFunction = [l newFunctionWithName:@"vbehind"]; r.fragmentFunction = [l newFunctionWithName:@"fplain"];
        r.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float; r.vertexDescriptor = layout;
        id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:r error:&e];
        if (!p) { NSLog(@"%@", e); return 1; }
        id<MTLCommandBuffer> b = [q commandBuffer];
        MTLRenderPassDescriptor *a = [MTLRenderPassDescriptor new]; a.colorAttachments[0].texture = target;
        a.colorAttachments[0].loadAction = MTLLoadActionClear; a.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> n = [b renderCommandEncoderWithDescriptor:a]; [n setRenderPipelineState:p];
        [n setVertexBuffer:mesh offset:9 * sizeof(In) atIndex:30];
        [n drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [n endEncoding];
        id<MTLBlitCommandEncoder> c = [b blitCommandEncoder];
        [c copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(Side, Side, 1)
                  toBuffer:back destinationOffset:0 destinationBytesPerRow:Side * 16 destinationBytesPerImage:Draws * 16];
        [c endEncoding]; submit(b);
        const float want[4] = {3 + 2, 0, 2, 4};
        if (memcmp((const float *)back.contents + 3 * 4, want, 16)) { puts("FAIL a buffer read behind its bind offset"); failed = 1; }
    }
    printf("%d draws or dispatches%*s median ms: GPU, commit to completed\n", Draws, 20, "");
    for (int t = 0; t < 7; ++t) {
        MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
        r.vertexFunction = [l newFunctionWithName:draws[t].v]; r.fragmentFunction = [l newFunctionWithName:draws[t].f];
        r.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
        layout.layouts[30].stride = draws[t].strides ? MTLBufferLayoutStrideDynamic : sizeof(In);
        if (draws[t].fetch) r.vertexDescriptor = layout;
        id<MTLRenderPipelineState> p = [d newRenderPipelineStateWithDescriptor:r error:&e];
        if (!p) { NSLog(@"%@", e); return 1; }
        double v[Runs], w[Runs];
        for (int run = -Warm; run <= Runs; ++run) {
            id<MTLCommandBuffer> b = [q commandBuffer];
            MTLRenderPassDescriptor *a = [MTLRenderPassDescriptor new]; a.colorAttachments[0].texture = target;
            a.colorAttachments[0].loadAction = MTLLoadActionClear; a.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> n = [b renderCommandEncoderWithDescriptor:a]; [n setRenderPipelineState:p];
            if (draws[t].strides) [n setVertexBuffer:mesh offset:0 attributeStride:sizeof(In) atIndex:30];
            else [n setVertexBuffer:mesh offset:0 atIndex:30];
            for (int j = 0; j < Draws; ++j) {
                for (int s = 0; s < draws[t].slots; ++s) {
                    [n setVertexBuffer:data offset:block(j, s) * Block atIndex:s];
                    [n setFragmentBuffer:data offset:block(j, s) * Block atIndex:s];
                }
                if (draws[t].strides) [n setVertexBufferOffset:(NSUInteger)j * 3 * sizeof(In) attributeStride:sizeof(In) atIndex:30];
                else if (draws[t].moves) [n setVertexBufferOffset:(NSUInteger)j * 3 * sizeof(In) atIndex:30];
                [n drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:draws[t].moves ? 0 : j * 3 vertexCount:3];
            }
            [n endEncoding];
            if (run == Runs) {
                id<MTLBlitCommandEncoder> c = [b blitCommandEncoder];
                [c copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(Side, Side, 1)
                          toBuffer:back destinationOffset:0 destinationBytesPerRow:Side * 16 destinationBytesPerImage:Draws * 16];
                [c endEncoding];
            }
            const double ms = submit(b);
            if (run >= 0 && run < Runs) v[run] = ms, w[run] = waited;
        }
        int wrong = 0;
        for (int j = 0; j < Draws; ++j) {
            float sum = 0; for (int s = 0; s < draws[t].slots; ++s) sum += held(block(j, s), 0) + held(block(j, s), 1);
            const float want[4] = {j % 251 + sum, j / 251 + sum, 1 + sum, 2 + sum};
            wrong += memcmp((const float *)back.contents + j * 4, want, 16) != 0;
        }
        if (wrong) { printf("FAIL %s: %d wrong pixels\n", draws[t].name, wrong); failed = 1; }
        printf("%-52s %8.3f %8.3f\n", draws[t].name, median(v, Runs), median(w, Runs)); fflush(stdout);
    }

    const int counts[] = {2, 12, 24};
    id<MTLBuffer> out = [d newBufferWithLength:(NSUInteger)Draws * 256 options:MTLResourceStorageModeShared];
    for (int t = 0; t < 3; ++t) {
        id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[l newFunctionWithName:[NSString stringWithFormat:@"k%d", counts[t]]] error:&e];
        if (!p) { NSLog(@"%@", e); return 1; }
        memset(out.contents, 0, out.length);
        double v[Runs], w[Runs];
        for (int run = -Warm; run < Runs; ++run) {
            id<MTLCommandBuffer> b = [q commandBuffer]; id<MTLComputeCommandEncoder> n = [b computeCommandEncoder]; [n setComputePipelineState:p];
            for (int j = 0; j < Draws; ++j) {
                for (int s = 0; s < counts[t]; ++s) [n setBuffer:data offset:block(j, s) * Block atIndex:s];
                [n setBuffer:out offset:(NSUInteger)j * 256 atIndex:30];
                [n dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            }
            [n endEncoding];
            const double ms = submit(b);
            if (run >= 0) v[run] = ms, w[run] = waited;
        }
        int wrong = 0;
        for (int j = 0; j < Draws; ++j) {
            float sum = 0; for (int s = 0; s < counts[t]; ++s) sum += held(block(j, s), 0);
            const float *got = (const float *)((const char *)out.contents + (NSUInteger)j * 256);
            wrong += got[0] != sum || got[3] != sum;
        }
        if (wrong) { printf("FAIL dispatches with %d slots: %d wrong values\n", counts[t], wrong); failed = 1; }
        char name[64]; snprintf(name, sizeof name, "dispatches, %d slots", counts[t]);
        printf("%-52s %8.3f %8.3f\n", name, median(v, Runs), median(w, Runs)); fflush(stdout);
    }
    puts(failed ? "crossings: FAIL" : "crossings: all values right");
    return failed;
} }
