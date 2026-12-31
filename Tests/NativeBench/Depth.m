// SPDX-License-Identifier: GPL-3.0-only
// Whether hidden layers stay cheap: a depth prepass, then full screen layers behind it. With the early depth
// test a hidden layer with an expensive shader costs almost nothing, and with hierarchical depth many cheap
// hidden layers cost almost nothing either. GPU time from the command buffer; a few pixels are checked.
// Built twice: through Ready (RNMConnect) and, with -DNATIVE, on the Mac's own Metal to check itself.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#ifndef NATIVE
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"
#endif

enum { W = 1920, H = 1080, Warm = 8, Runs = 16, Layers = 8, Cheap = 64 };
typedef struct {
    const char *name;
    MTLPixelFormat format, color;
    MTLTextureUsage usage, colorUsage;
    BOOL heap, split, sampled, mips;
} Config;

static id<MTLDevice> d;
static id<MTLCommandQueue> q;
static id<MTLLibrary> library;
static id<MTLComputePipelineState> sample;
static id<MTLBuffer> sampled, pixel;
static int wrong;

static void check(BOOL ok, const char *what) {
    if (!ok) { fprintf(stderr, "failed: %s\n", what); exit(1); }
}

static id<MTLTexture> texture(MTLPixelFormat format, MTLTextureUsage usage, BOOL mips, id<MTLHeap> heap, NSUInteger *at) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:W height:H mipmapped:mips];
    t.usage = usage;
    t.storageMode = MTLStorageModePrivate;
    id<MTLTexture> made;
    if (heap) {
        MTLSizeAndAlign fit = [d heapTextureSizeAndAlignWithDescriptor:t];
        *at = (*at + fit.align - 1) / fit.align * fit.align;
        made = [heap newTextureWithDescriptor:t offset:*at];
        *at += fit.size;
    } else {
        made = [d newTextureWithDescriptor:t];
    }
    check(made != nil, "texture");
    return made;
}

static id<MTLRenderPipelineState> pipeline(NSString *fragment, Config c) {
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = [library newFunctionWithName:@"layer"];
    p.fragmentFunction = fragment ? [library newFunctionWithName:fragment] : nil;
    p.colorAttachments[0].pixelFormat = c.color;
    if (!fragment) p.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
    p.depthAttachmentPixelFormat = c.format;
    if (c.format == MTLPixelFormatDepth32Float_Stencil8) p.stencilAttachmentPixelFormat = c.format;
    NSError *e = nil;
    id<MTLRenderPipelineState> made = [d newRenderPipelineStateWithDescriptor:p error:&e];
    if (!made) { NSLog(@"%@", e); exit(1); }
    return made;
}

static id<MTLDepthStencilState> state(MTLCompareFunction compare, BOOL write, BOOL stencil, MTLStencilOperation pass) {
    MTLDepthStencilDescriptor *s = [MTLDepthStencilDescriptor new];
    s.depthCompareFunction = compare;
    s.depthWriteEnabled = write;
    if (stencil) {
        MTLStencilDescriptor *f = [MTLStencilDescriptor new];
        f.stencilCompareFunction = pass == MTLStencilOperationReplace ? MTLCompareFunctionAlways : MTLCompareFunctionEqual;
        f.depthStencilPassOperation = pass;
        s.frontFaceStencil = s.backFaceStencil = f;
    }
    return [d newDepthStencilStateWithDescriptor:s];
}

static MTLRenderPassDescriptor *pass(id<MTLTexture> color, id<MTLTexture> depth, BOOL clearColor, BOOL clearDepth) {
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor new];
    r.colorAttachments[0].texture = color;
    r.colorAttachments[0].loadAction = clearColor ? MTLLoadActionClear : MTLLoadActionLoad;
    r.colorAttachments[0].storeAction = MTLStoreActionStore;
    r.depthAttachment.texture = depth;
    r.depthAttachment.loadAction = clearDepth ? MTLLoadActionClear : MTLLoadActionLoad;
    r.depthAttachment.storeAction = MTLStoreActionStore;
    r.depthAttachment.clearDepth = 1;
    if (depth.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
        r.stencilAttachment.texture = depth;
        r.stencilAttachment.loadAction = r.depthAttachment.loadAction;
        r.stencilAttachment.storeAction = MTLStoreActionStore;
    }
    return r;
}

typedef struct {
    float z, step;
    int count;
    MTLCompareFunction compare;
    __unsafe_unretained NSString *fragment;
    BOOL shaded; // whether the layers must reach the color target
} Draw;

// Median GPU time of prepass plus layers; the center pixel says whether the layers were shaded.
static double run(Config c, id<MTLTexture> color, id<MTLTexture> depth, Draw draw, const char *row) {
    BOOL stencil = c.format == MTLPixelFormatDepth32Float_Stencil8;
    id<MTLRenderPipelineState> first = pipeline(nil, c);
    id<MTLRenderPipelineState> then = draw.count ? pipeline(draw.fragment, c) : nil;
    id<MTLDepthStencilState> prepass = state(MTLCompareFunctionLess, YES, stencil, MTLStencilOperationReplace);
    id<MTLDepthStencilState> test = state(draw.compare, NO, stencil, MTLStencilOperationKeep);
    double times[Runs];
    for (int i = -Warm; i < Runs; ++i) @autoreleasepool {
        id<MTLCommandBuffer> b = [q commandBuffer];
        float z = 0.5f;
        id<MTLRenderCommandEncoder> e = [b renderCommandEncoderWithDescriptor:pass(color, depth, YES, YES)];
        [e setRenderPipelineState:first];
        [e setDepthStencilState:prepass];
        if (stencil) [e setStencilReferenceValue:1];
        [e setVertexBytes:&z length:sizeof z atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        if (c.split || c.sampled) {
            [e endEncoding];
            if (c.sampled) {
                id<MTLComputeCommandEncoder> k = [b computeCommandEncoder];
                [k setComputePipelineState:sample];
                [k setTexture:depth atIndex:0];
                [k setBuffer:sampled offset:0 atIndex:0];
                [k dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [k endEncoding];
            }
            e = [b renderCommandEncoderWithDescriptor:pass(color, depth, NO, NO)];
            if (stencil) [e setStencilReferenceValue:1];
        }
        if (draw.count) {
            [e setRenderPipelineState:then];
            [e setDepthStencilState:test];
            for (int layer = 0; layer < draw.count; ++layer) {
                float at = draw.z + layer * draw.step;
                float shade[4] = {0, (layer + 1) / (float)draw.count, 1, 1};
                [e setVertexBytes:&at length:sizeof at atIndex:0];
                [e setFragmentBytes:shade length:sizeof shade atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
        }
        [e endEncoding];
        [b commit];
        [b waitUntilCompleted];
        if (b.error) { NSLog(@"%@", b.error); exit(1); }
        if (i >= 0) times[i] = (b.GPUEndTime - b.GPUStartTime) * 1e3;
    }
    // Four pixels of the last run: blue where a layer passed, black where none did.
    id<MTLCommandBuffer> b = [q commandBuffer];
    id<MTLBlitCommandEncoder> z = [b blitCommandEncoder];
    const NSUInteger at[4][2] = {{0, 0}, {W - 1, 0}, {W / 2, H / 2}, {W / 3, H - 1}};
    for (int i = 0; i < 4; ++i)
        [z copyFromTexture:color sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(at[i][0], at[i][1], 0)
                sourceSize:MTLSizeMake(1, 1, 1) toBuffer:pixel destinationOffset:i * 256
           destinationBytesPerRow:256 destinationBytesPerImage:256];
    [z endEncoding];
    [b commit];
    [b waitUntilCompleted];
    for (int i = 0; i < 4; ++i) {
        const uint8_t *p = (const uint8_t *)pixel.contents + i * 256;
        // Blue is the first byte of BGRA8 and the third of RGBA8.
        int blue = p[c.color == MTLPixelFormatBGRA8Unorm ? 0 : 2];
        if ((blue > 200) != draw.shaded) {
            printf("WRONG: %s, %s: pixel %d is %d %d %d\n", c.name, row, i, p[0], p[1], p[2]);
            ++wrong;
            break;
        }
    }
    qsort_b(times, Runs, sizeof *times, ^int(const void *a, const void *b) {
        double x = *(const double *)a, y = *(const double *)b;
        return x < y ? -1 : x > y;
    });
    return times[Runs / 2];
}

static void measure(Config c) { @autoreleasepool {
    id<MTLHeap> heap = nil;
    if (c.heap) {
        MTLHeapDescriptor *h = [MTLHeapDescriptor new];
        h.type = MTLHeapTypePlacement;
        h.storageMode = MTLStorageModePrivate;
        h.size = 64 << 20;
        heap = [d newHeapWithDescriptor:h];
        check(heap != nil, "heap");
    }
    NSUInteger at = 0;
    id<MTLTexture> depth = texture(c.format, c.usage, c.mips, heap, &at);
    id<MTLTexture> color = texture(c.color, c.colorUsage, NO, heap, &at);
    // Behind the prepass (0.5) or at it for the hidden rows, in front of it for the visible ones.
    Draw none = {0, 0, 0, MTLCompareFunctionAlways, nil, NO};
    Draw hidden = {0.9f, -0.04f, Layers, MTLCompareFunctionLessEqual, @"expensive", NO};
    Draw behindEqual = {0.9f, -0.04f, Layers, MTLCompareFunctionEqual, @"expensive", NO};
    Draw same = {0.5f, 0, 1, MTLCompareFunctionEqual, @"expensive", YES};
    Draw late = {0.9f, -0.04f, Layers, MTLCompareFunctionLessEqual, @"late", NO};
    Draw many = {0.9f, -0.004f, Cheap, MTLCompareFunctionLessEqual, @"cheap", NO};
    Draw seen = {0.4f, -0.004f, Cheap, MTLCompareFunctionLessEqual, @"cheap", YES};
    double base = run(c, color, depth, none, "prepass only");
    double one = run(c, color, depth, same, "one visible layer, equal") - base;
    double eight = run(c, color, depth, hidden, "8 hidden, lessequal") - base;
    double equal = run(c, color, depth, behindEqual, "8 hidden, equal") - base;
    double written = run(c, color, depth, late, "8 hidden, depth written") - base;
    double cheap = run(c, color, depth, many, "64 cheap hidden") - base;
    double shown = run(c, color, depth, seen, "64 cheap visible") - base;
    printf("%-44s %7.3f | %7.3f %7.3f %7.3f %7.3f | %7.3f %7.3f\n", c.name, base, one, eight, equal, written, cheap, shown);
    fflush(stdout);
} }

int main(void) { @autoreleasepool {
    setvbuf(stdout, NULL, _IONBF, 0);
#ifdef NATIVE
    d = MTLCreateSystemDefaultDevice();
#else
    if (!RNMConnect()) return 1;
    d = RNMHostedDevice();
#endif
    q = [d newCommandQueue];
    NSError *e = nil;
    NSString *dir = [NSProcessInfo.processInfo.arguments[0] stringByDeletingLastPathComponent];
    library = [d newLibraryWithURL:[NSURL fileURLWithPath:[dir stringByAppendingPathComponent:@"Depth.metallib"]] error:&e];
    if (!library) { NSLog(@"%@", e); return 1; }
    sample = [d newComputePipelineStateWithFunction:[library newFunctionWithName:@"sample_depth"] error:&e];
    check(sample != nil, "sampling pipeline");
    sampled = [d newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    pixel = [d newBufferWithLength:4096 options:MTLResourceStorageModeShared];

    const MTLPixelFormat D = MTLPixelFormatDepth32Float, S = MTLPixelFormatDepth32Float_Stencil8,
        BGRA = MTLPixelFormatBGRA8Unorm;
    const MTLTextureUsage RT = MTLTextureUsageRenderTarget, R = RT | MTLTextureUsageShaderRead,
        V = R | MTLTextureUsagePixelFormatView, U = R | MTLTextureUsageShaderWrite;
    const Config warming = {"warming", D, BGRA, RT, RT, NO, NO, NO, NO};
    // The first row would pay for the clocks' rise.
    id<MTLTexture> warm = texture(D, RT, NO, nil, NULL), first = texture(BGRA, RT, NO, nil, NULL);
    run(warming, first, warm, (Draw){0.4f, -0.04f, Layers, MTLCompareFunctionLessEqual, @"expensive", YES}, "warming");
    printf("GPU ms, %dx%d; layer columns are over the prepass\n", W, H);
    printf("%-44s %7s | %7s %7s %7s %7s | %7s %7s\n", "depth target / how", "prepass", "1 shown", "8 hid<=", "8 hid==", "8 late",
           "64 hid", "64 seen");
    const Config configs[] = {
        {"D32 attach, one pass", D, BGRA, RT, RT, NO, NO, NO, NO},
        {"D32 attach, two passes", D, BGRA, RT, RT, NO, YES, NO, NO},
        {"D32 read, one pass", D, BGRA, R, RT, NO, NO, NO, NO},
        {"D32 read, two passes", D, BGRA, R, RT, NO, YES, NO, NO},
        {"D32 read, sampled between", D, BGRA, R, RT, NO, NO, YES, NO},
        {"D32 read+view, sampled between", D, BGRA, V, RT, NO, NO, YES, NO},
        {"D32 read, sampled between, heap", D, BGRA, R, RT, YES, NO, YES, NO},
        {"D32S8 attach, one pass", S, BGRA, RT, RT, NO, NO, NO, NO},
        {"D32S8 read, two passes", S, BGRA, R, RT, NO, YES, NO, NO},
        {"D32S8 read, sampled between", S, BGRA, R, RT, NO, NO, YES, NO},
        {"D32S8 read+view, sampled between", S, BGRA, V, RT, NO, NO, YES, NO},
        {"D32 read with mips (no HTILE on Vega)", D, BGRA, R, RT, NO, NO, NO, YES},
    };
    for (size_t i = 0; i < sizeof configs / sizeof *configs; ++i) measure(configs[i]);

    // The color target's usage: what 64 visible cheap layers cost to write.
    printf("-- color target usage (read \"64 seen\")\n");
    const struct { const char *name; MTLPixelFormat format; MTLTextureUsage usage; BOOL heap; } colors[] = {
        {"BGRA8 attach", BGRA, RT, NO}, {"BGRA8 read", BGRA, R, NO}, {"BGRA8 read, heap", BGRA, R, YES},
        {"BGRA8 read+view", BGRA, V, NO}, {"BGRA8 read+write", BGRA, U, NO},
        {"RGBA8 read", MTLPixelFormatRGBA8Unorm, R, NO}, {"RGBA8 read+view", MTLPixelFormatRGBA8Unorm, V, NO},
    };
    for (size_t i = 0; i < sizeof colors / sizeof *colors; ++i) {
        Config c = {colors[i].name, D, colors[i].format, R, colors[i].usage, colors[i].heap, NO, NO, NO};
        measure(c);
    }
    if (wrong) { printf("FAILED: %d rows with wrong pixels\n", wrong); return 1; }
    printf("pixels right\n");
    return 0;
} }
