#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"
typedef float Row[64][4];
static NSURL *lib;
static id<MTLLibrary> L; static id<MTLDevice> D; static id<MTLCommandQueue> Q;
static NSMutableArray<NSString *> *names; static NSMutableData *results;
static id<MTLRenderPipelineState> makePipe(NSString *v, NSString *f, MTLVertexDescriptor *vd, NSString *name) {
    MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new]; NSError *e = nil;
    r.vertexFunction = [L newFunctionWithName:v]; r.fragmentFunction = [L newFunctionWithName:f];
    r.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float; r.vertexDescriptor = vd;
    r.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
    id<MTLRenderPipelineState> p = [D newRenderPipelineStateWithDescriptor:r error:&e];
    if (!p) printf("NOPIPE %s: %s\n", name.UTF8String, e.localizedDescription.UTF8String);
    return p;
}
static void pass(NSString *name, id<MTLRenderPipelineState> p, void (^before)(id<MTLCommandBuffer>), void (^body)(id<MTLRenderCommandEncoder>)) {
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:64 height:1 mipmapped:NO];
    x.storageMode = MTLStorageModePrivate; x.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> t = [D newTextureWithDescriptor:x]; id<MTLBuffer> back = [D newBufferWithLength:1024 options:0];
    memset(back.contents, 0x7e, 1024);
    if (p) {
        id<MTLCommandBuffer> b = [Q commandBuffer]; if (before) before(b);
        MTLRenderPassDescriptor *a = [MTLRenderPassDescriptor new]; a.colorAttachments[0].texture = t;
        a.colorAttachments[0].loadAction = MTLLoadActionClear; a.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> n = [b renderCommandEncoderWithDescriptor:a]; [n setRenderPipelineState:p]; body(n); [n endEncoding];
        id<MTLBlitCommandEncoder> c = [b blitCommandEncoder];
        [c copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,1,1) toBuffer:back destinationOffset:0 destinationBytesPerRow:1024 destinationBytesPerImage:1024];
        [c endEncoding]; [b commit]; [b waitUntilCompleted];
        if (b.error) printf("ERR %s: %s\n", name.UTF8String, b.error.localizedDescription.UTF8String);
    }
    [names addObject:name]; [results appendBytes:back.contents length:1024];
}
static MTLVertexDescriptor *one(MTLVertexFormat f, NSUInteger off, NSUInteger stride, MTLVertexStepFunction s, NSUInteger rate) {
    MTLVertexDescriptor *v = [MTLVertexDescriptor new]; v.attributes[0].format = f; v.attributes[0].offset = off; v.attributes[0].bufferIndex = 0;
    v.layouts[0].stride = stride; v.layouts[0].stepFunction = s; v.layouts[0].stepRate = rate; return v;
}
static void px(id<MTLRenderCommandEncoder> n, uint32_t v) { [n setVertexBytes:&v length:4 atIndex:20]; }
static void all(void) {
    Q = [D newCommandQueue]; NSError *e = nil; L = [D newLibraryWithURL:lib error:&e]; if (!L) { NSLog(@"%@", e); exit(1); }
    names = [NSMutableArray new]; results = [NSMutableData new];
    uint8_t bytes[4096]; for (int i = 0; i < 4096; ++i) bytes[i] = (uint8_t)(i * 37 + (i >> 5) * 11 + 3);
    id<MTLBuffer> raw = [D newBufferWithBytes:bytes length:4096 options:0];
    float fl[1024]; for (int i = 0; i < 1024; ++i) fl[i] = i * 0.5f;
    id<MTLBuffer> nums = [D newBufferWithBytes:fl length:4096 options:0];
    // Formats, fetched to float, uint and int where the class allows.
    const struct { int f; char k; } F[] = {{1,'u'},{2,'u'},{3,'u'},{4,'i'},{5,'i'},{6,'i'},{7,'f'},{8,'f'},{9,'f'},{10,'f'},{11,'f'},{12,'f'},{13,'u'},{14,'u'},{15,'u'},{16,'i'},{17,'i'},{18,'i'},{19,'f'},{20,'f'},{21,'f'},{22,'f'},{23,'f'},{24,'f'},
        {32,'i'},{33,'i'},{34,'i'},{35,'i'},{36,'u'},{37,'u'},{38,'u'},{39,'u'},{40,'f'},{41,'f'},{42,'f'},{45,'u'},{46,'i'},{47,'f'},{48,'f'},{49,'u'},{50,'i'},{51,'f'},{52,'f'},{54,'f'},{55,'f'},{1,'f'},{3,'f'},{6,'f'},{15,'f'},{18,'f'},{45,'f'},{50,'f'}};
    for (unsigned i = 0; i < sizeof F / sizeof *F; ++i) {
        NSString *n = [NSString stringWithFormat:@"format %d as %c", F[i].f, F[i].k];
        id<MTLRenderPipelineState> p = makePipe(F[i].k == 'f' ? @"vf" : F[i].k == 'u' ? @"vu" : @"vi", @"ff", one(F[i].f, 4, 20, MTLVertexStepFunctionPerVertex, 1), n);
        pass(n, p, nil, ^(id<MTLRenderCommandEncoder> c) { [c setVertexBuffer:raw offset:64 atIndex:0]; px(c, 0); [c drawPrimitives:MTLPrimitiveTypePoint vertexStart:3 vertexCount:8]; });
    }
    const struct { const char *n; MTLVertexStepFunction s; int rate; } S[] = {{"vertex", 1, 1}, {"instance 1", 2, 1}, {"instance 3", 2, 3}, {"constant", 0, 0}};
    uint16_t ix[] = {5, 1, 7, 2, 0, 6, 3, 4}; id<MTLBuffer> ib = [D newBufferWithBytes:ix length:16 options:0];
    MTLDrawIndexedPrimitivesIndirectArguments ia = {8, 5, 0, 2, 4}; id<MTLBuffer> args = [D newBufferWithBytes:&ia length:sizeof ia options:0];
    for (int i = 0; i < 4; ++i) for (int m = 0; m < 3; ++m) {
        NSString *n = [NSString stringWithFormat:@"step %s draw %d", S[i].n, m];
        id<MTLRenderPipelineState> p = makePipe(@"vf", @"ff", one(MTLVertexFormatFloat4, 4, 24, S[i].s, S[i].rate), n);
        pass(n, p, nil, ^(id<MTLRenderCommandEncoder> c) { [c setVertexBuffer:nums offset:16 atIndex:0]; px(c, 0);
            if (m == 0) [c drawPrimitives:MTLPrimitiveTypePoint vertexStart:3 vertexCount:8 instanceCount:5 baseInstance:4];
            if (m == 1) [c drawIndexedPrimitives:MTLPrimitiveTypePoint indexCount:8 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:5 baseVertex:2 baseInstance:4];
            if (m == 2) [c drawIndexedPrimitives:MTLPrimitiveTypePoint indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 indirectBuffer:args indirectBufferOffset:0]; });
    }
    MTLVertexDescriptor *f4 = one(MTLVertexFormatFloat4, 0, 16, MTLVertexStepFunctionPerVertex, 1);
    for (NSString *f in @[@"vshare", @"vneg"]) pass(f, makePipe(f, @"ff", f4, f), nil, ^(id<MTLRenderCommandEncoder> c) {
        [c setVertexBuffer:nums offset:256 atIndex:0]; px(c, 0); [c drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:8];
        [c setVertexBufferOffset:512 atIndex:0]; px(c, 8); [c drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:8]; });
    // Strides that change with nothing else, a bind without one, bytes in the layout's slot, a state change between.
    MTLVertexDescriptor *dyn = one(MTLVertexFormatFloat4, 0, MTLBufferLayoutStrideDynamic, MTLVertexStepFunctionPerVertex, 1);
    id<MTLRenderPipelineState> pd = makePipe(@"vf", @"ff", dyn, @"dynamic"), ps = makePipe(@"vf", @"ff", f4, @"static");
    pass(@"dynamic", pd, nil, ^(id<MTLRenderCommandEncoder> c) {
        const NSUInteger st[] = {16, 32, 4, 0, 20, 16}; [c setVertexBuffer:nums offset:0 attributeStride:16 atIndex:0];
        for (int i = 0; i < 6; ++i) { [c setVertexBufferOffset:0 attributeStride:st[i] atIndex:0]; px(c, i * 8); [c drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:8]; }
        [c setRenderPipelineState:ps]; px(c, 48); [c drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:8];
        [c setRenderPipelineState:pd]; [c setVertexBytes:(const float *)nums.contents + 40 length:512 attributeStride:32 atIndex:0]; px(c, 56); [c drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:8]; });
    for (int k = 0; k < 2; ++k) pass(k ? @"depth range, dynamic" : @"depth range", makePipe(@"vz", @"fz", k ? dyn : f4, @"fz"), nil, ^(id<MTLRenderCommandEncoder> c) {
        for (int j = 0; j < 8; ++j) { [c setViewport:(MTLViewport){0, 0, 64, 1, 0.25, j & 1 ? 1.5 : 1}];
            if (k) [c setVertexBuffer:nums offset:j * 256 attributeStride:j & 2 ? 4 : 32 atIndex:0]; else [c setVertexBuffer:nums offset:j * 256 atIndex:0];
            px(c, j * 8); [c drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:8]; } });
    MTLVertexDescriptor *m16 = [MTLVertexDescriptor new];
    for (int i = 0; i < 16; ++i) { m16.attributes[i].format = MTLVertexFormatFloat4; m16.attributes[i].bufferIndex = i; m16.layouts[i].stride = 16; }
    pass(@"many", makePipe(@"vmany", @"fmany", m16, @"many"), nil, ^(id<MTLRenderCommandEncoder> c) {
        for (int j = 0; j < 8; ++j) {
            for (int i = 0; i < 16; ++i) { [c setVertexBuffer:nums offset:(i * 3 + j) * 16 atIndex:i]; [c setFragmentBuffer:nums offset:(i + j * 2) * 256 % 3840 atIndex:i]; }
            for (int i = 21; i < 24; ++i) [c setVertexBuffer:nums offset:(i + j) * 16 % 3840 / 256 * 256 atIndex:i];
            px(c, j * 8); [c drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:8]; } });
    id<MTLBuffer> made = [D newBufferWithLength:4096 options:MTLResourceStorageModePrivate];
    id<MTLComputePipelineState> k = [D newComputePipelineStateWithFunction:[L newFunctionWithName:@"fill"] error:&e];
    pass(@"written before", ps, ^(id<MTLCommandBuffer> b) { id<MTLComputeCommandEncoder> c = [b computeCommandEncoder]; float s = 3; [c setComputePipelineState:k]; [c setBuffer:made offset:0 atIndex:0]; [c setBytes:&s length:4 atIndex:1]; [c dispatchThreads:MTLSizeMake(1024,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)]; [c endEncoding]; },
        ^(id<MTLRenderCommandEncoder> c) { [c setVertexBuffer:made offset:32 atIndex:0]; px(c, 0); [c drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:8]; });
}
int main(void) { @autoreleasepool {
    if (!RNMConnect()) return 1;
    lib = [NSURL fileURLWithPath:[[NSProcessInfo.processInfo.arguments[0] stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"PullDiff.metallib"]];
    D = RNMHostedDevice(); all(); NSArray *n = names; NSData *r = results;
    D = MTLCreateSystemDefaultDevice(); printf("reference %s\n", D.name.UTF8String); all();
    int bad = 0;
    for (NSUInteger i = 0; i < n.count; ++i) {
        const float *a = (const float *)((const char *)r.bytes + i * 1024), *b = (const float *)((const char *)results.bytes + i * 1024); int w = 0, first = -1;
        for (int j = 0; j < 256; ++j) if (memcmp(a + j, b + j, 4) && !(isnan(a[j]) && isnan(b[j]))) { ++w; if (first < 0) first = j; }
        if (w) { ++bad; printf("DIFF %s: %d, first %d: %.9g want %.9g\n", [n[i] UTF8String], w, first, a[first], b[first]); }
    }
    printf("pulldiff: %lu cases, %d differ\n", n.count, bad); return 0;
} }
