// SPDX-License-Identifier: GPL-3.0-only
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>

enum { Side = 64, Pitch = Side * 4, Bytes = Pitch * Side };
static const uint8_t source[4][4] = {
    {173, 31, 100, 64}, {210, 33, 45, 128}, {48, 243, 92, 181}, {98, 134, 91, 224}};
static const uint8_t shade[4][4] = {{128, 240, 255, 255}, {38, 8, 255, 0}, {255, 7, 0, 0}, {0, 0, 0, 0}};
static const uint8_t clear[4] = {32, 64, 96, 80};
static id<MTLDevice> device;
static id<MTLLibrary> library;
static id<MTLCommandQueue> queue;

static void require(BOOL ok, NSString *what) {
    if (!ok) {
        fprintf(stderr, "Sampling test failed: %s\n", what.UTF8String);
        exit(2);
    }
}
static void finish(id<MTLCommandBuffer> commands) {
    [commands commit];
    [commands waitUntilCompleted];
    require(commands.status == MTLCommandBufferStatusCompleted,
            commands.error.localizedDescription ?: @"command buffer");
}
static unsigned quadrant(unsigned x, unsigned y) { return (x >= Side / 2) + 2 * (y >= Side / 2); }
static id<MTLTexture> texture(const uint8_t rgba[4][4], MTLPixelFormat format) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                 width:Side
                                                                                height:Side
                                                                             mipmapped:NO];
    d.storageMode = rgba ? MTLStorageModeShared : MTLStorageModePrivate;
    d.usage = rgba ? MTLTextureUsageShaderRead : MTLTextureUsageRenderTarget;
    id<MTLTexture> image = [device newTextureWithDescriptor:d];
    require(image != nil, @"2D texture");
    if (rgba) {
        uint8_t pixels[Bytes];
        for (unsigned y = 0; y < Side; y++)
            for (unsigned x = 0; x < Side; x++)
                memcpy(pixels + y * Pitch + x * 4, rgba[quadrant(x, y)], 4);
        [image replaceRegion:MTLRegionMake2D(0, 0, Side, Side)
                 mipmapLevel:0
                   withBytes:pixels
                 bytesPerRow:Pitch];
    }
    return image;
}
static id<MTLSamplerState> sampler(BOOL repeating) {
    MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
    d.sAddressMode = repeating ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeClampToEdge;
    d.tAddressMode = MTLSamplerAddressModeClampToEdge;
    d.minFilter = MTLSamplerMinMagFilterNearest;
    d.magFilter = MTLSamplerMinMagFilterNearest;
    d.normalizedCoordinates = YES;
    id<MTLSamplerState> state = [device newSamplerStateWithDescriptor:d];
    require(state != nil, @"sampler state");
    return state;
}
// Hand the GPU an offset into a private argument buffer. A transport
// that tries to read indirect counts through CPU contents cannot pass.
static id<MTLBuffer> privateArgs(id<MTLCommandBuffer> cb, const uint32_t *words, NSUInteger length) {
    id<MTLBuffer> host = [device newBufferWithBytes:words length:length options:MTLResourceStorageModeShared];
    id<MTLBuffer> args = [device newBufferWithLength:length options:MTLResourceStorageModePrivate];
    require(host != nil && args != nil, @"indirect argument buffers");
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:host sourceOffset:0 toBuffer:args destinationOffset:0 size:length];
    [blit endEncoding];
    return args;
}

// Exercise the complete external image -> PyroWave packet path without
// touching a monitor or opening a game. This is a correctness check, not
// an FPS benchmark. The render target rotates among three private images.
static void pyrowave(void) {
    require(RNMPyrowave(), @"PyroWave route required");
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:1920 height:1080 mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> images[3];
    for (unsigned i = 0; i < 3; i++) {
        images[i] = [device newTextureWithDescriptor:d];
        require(images[i] != nil, @"private presentation image");
    }
    NSUInteger total = 0;
    for (unsigned i = 0; i < 640; i++) @autoreleasepool {
        id<MTLTexture> image = images[i % 3];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = image;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor =
            MTLClearColorMake((i % 31) / 30., (i % 61) / 60., (i % 127) / 126., 1.);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
        require(r != nil, @"presentation render encoder");
        [r endEncoding];
        finish(cb);
        const void *packet = NULL;
        size_t size = 0;
        require(RNMEncodeDrawable(image, &packet, &size) && packet && size >= 8, @"presentation encode");
        total += size;
    }
    printf("private BGRA8 1920x1080 PyroWave frames=640 bytes=%lu\n", (unsigned long)total);
}

static void vertexOnly(void) {
    NSError *error = nil;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [library newFunctionWithName:@"ready_vertex_work"];
    require(d.vertexFunction != nil, @"vertex-only entry");
    d.rasterizationEnabled = NO;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
    require(pipeline != nil, error.localizedDescription ?: @"vertex-only pipeline");
    enum { vertices = 36, bytes = vertices * 4 };
    id<MTLBuffer> data = [device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> read = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    require(data && read, @"vertex write buffers");
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.renderTargetWidth = 16;
    pass.renderTargetHeight = 16;
    pass.defaultRasterSampleCount = 1;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
    require(r != nil, @"targetless render encoder");
    [r setRenderPipelineState:pipeline];
    [r setVertexBuffer:data offset:0 atIndex:0];
    [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:vertices];
    [r endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:data sourceOffset:0 toBuffer:read destinationOffset:0 size:bytes];
    [blit endEncoding];
    finish(cb);
    const uint32_t *values = read.contents;
    for (unsigned i = 0; i < vertices; ++i) require(values[i] == (i + 7) * 13, @"vertex write mismatch");
    puts("vertex-only pass wrote 36 values without attachments");
}

static void depthAndBC(void) {
    const MTLPixelFormat formats[] = {MTLPixelFormatDepth16Unorm, MTLPixelFormatDepth32Float,
                                      MTLPixelFormatDepth32Float_Stencil8};
    for (unsigned i = 0; i < 3; ++i) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:formats[i]
                                                                                     width:32 height:32 mipmapped:NO];
        d.textureType = MTLTextureType2DArray;
        d.arrayLength = 2;
        d.storageMode = MTLStorageModePrivate;
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
        if (i == 2) d.usage |= MTLTextureUsagePixelFormatView;
        id<MTLTexture> tex = [device newTextureWithDescriptor:d];
        require(tex && tex.pixelFormat == formats[i] && tex.usage == d.usage, @"depth allocation with broad usage");
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.depthAttachment.texture = tex;
        pass.depthAttachment.slice = 1;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.depthAttachment.clearDepth = .375;
        if (i == 2) {
            pass.stencilAttachment.texture = tex;
            pass.stencilAttachment.slice = 1;
            pass.stencilAttachment.loadAction = MTLLoadActionClear;
            pass.stencilAttachment.storeAction = MTLStoreActionStore;
            pass.stencilAttachment.clearStencil = 11;
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder = [cb renderCommandEncoderWithDescriptor:pass];
        require(encoder != nil, @"array depth pass");
        [encoder endEncoding];
        finish(cb);
    }
    puts("depth arrays with read, write and render usage passed");
    if (!device.supportsBCTextureCompression) return;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC4_RUnorm
                                                                                  width:8 height:8 mipmapped:NO];
    d.textureType = MTLTextureType3D;
    d.depth = 4;
    d.usage = MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex = [device newTextureWithDescriptor:d];
    require(tex && tex.depth == 4, @"BC4 volume");
    uint8_t expected[128], actual[128] = {0};
    for (unsigned i = 0; i < sizeof expected; ++i) expected[i] = (uint8_t)(i * 13 + 19);
    MTLRegion all = MTLRegionMake3D(0, 0, 0, 8, 8, 4);
    [tex replaceRegion:all mipmapLevel:0 slice:0 withBytes:expected bytesPerRow:16 bytesPerImage:32];
    [tex getBytes:actual bytesPerRow:16 bytesPerImage:32 fromRegion:all mipmapLevel:0 slice:0];
    require(memcmp(actual, expected, sizeof actual) == 0, @"BC4 volume readback");
    puts("BC4 volume passed (128 bytes)");
}

static int compute(id<MTLTexture> image, id<MTLSamplerState> nearest, BOOL indirect, BOOL concurrent) {
    NSError *error = nil;
    id<MTLFunction> fn = [library newFunctionWithName:@"ready_sample_compute"];
    require(fn != nil, @"compute entry");
    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:fn error:&error];
    require(pipeline != nil, error.localizedDescription ?: @"compute pipeline");
    id<MTLBuffer> output = [device newBufferWithLength:16 * sizeof(float)
                                               options:MTLResourceStorageModeShared];
    float *result = output.contents;
    require(result != NULL, @"compute buffer");
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    const uint32_t grid[] = {0, 1, 1, 1};
    id<MTLBuffer> args = indirect ? privateArgs(cb, grid, sizeof grid) : nil;
    id<MTLComputeCommandEncoder> c = concurrent
        ? [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent] : [cb computeCommandEncoder];
    [c setComputePipelineState:pipeline];
    [c setBuffer:output offset:0 atIndex:0];
    [c setTexture:image atIndex:0];
    [c setSamplerState:nearest atIndex:0];
    if (indirect)
        [c dispatchThreadgroupsWithIndirectBuffer:args indirectBufferOffset:4 threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    else
        [c dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [c endEncoding];
    finish(cb);
    double max = 0;
    for (unsigned i = 0; i < 16; i++) {
        double delta = fabs(result[i] - source[i / 4][i % 4] / 255.);
        if (!isfinite(delta))
            return 1;
        max = fmax(max, delta);
    }
    printf("sampleCompute channels=16 max_abs=%.9g\n", max);
    return max > 0.00001;
}
static int render(id<MTLTexture> image, id<MTLSamplerState> nearest, BOOL dynamic, BOOL indirect) {
    NSError *error = nil;
    id<MTLTexture> tint = texture(shade, MTLPixelFormatRGBA8Unorm);
    id<MTLSamplerState> repeat = sampler(YES);
    id<MTLTexture> color = texture(NULL, MTLPixelFormatBGRA8Unorm);
    id<MTLTexture> depth = texture(NULL, MTLPixelFormatDepth32Float);
    typedef struct {
        float position[2], padding[2], uv[2];
    } Corner;
    const Corner points[] = {{{-1, 1}, {5, 5}, {0, 0}}, {{3, 1}, {5, 5}, {2, 0}}, {{-1, -3}, {5, 5}, {0, 2}}};
    id<MTLBuffer> vertices = [device newBufferWithBytes:points
                                                 length:sizeof(points)
                                                options:MTLResourceStorageModeShared];
    id<MTLBuffer> read = [device newBufferWithLength:Bytes options:MTLResourceStorageModeShared];
    require(vertices && read, @"draw buffers");

    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [library newFunctionWithName:@"ready_sample_vertex"];
    d.fragmentFunction = [library newFunctionWithName:@"ready_sample_fragment"];
    require(d.vertexFunction && d.fragmentFunction, @"vertex and fragment entries");
    MTLVertexDescriptor *layout = [MTLVertexDescriptor new];
    layout.attributes[0].format = MTLVertexFormatFloat2;
    layout.attributes[1].format = MTLVertexFormatFloat2;
    layout.attributes[1].offset = offsetof(Corner, uv);
    layout.layouts[0].stride = dynamic ? MTLBufferLayoutStrideDynamic : sizeof(Corner);
    layout.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    layout.layouts[0].stepRate = 1;
    d.vertexDescriptor = layout;
    d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    MTLRenderPipelineColorAttachmentDescriptor *attachment = d.colorAttachments[0];
    attachment.pixelFormat = MTLPixelFormatBGRA8Unorm;
    attachment.blendingEnabled = YES;
    attachment.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    attachment.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    attachment.sourceAlphaBlendFactor = MTLBlendFactorOne;
    attachment.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    attachment.writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen | MTLColorWriteMaskAlpha;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
    require(pipeline != nil, error.localizedDescription ?: @"render pipeline");
    MTLDepthStencilDescriptor *depthConfig = [MTLDepthStencilDescriptor new];
    depthConfig.depthCompareFunction = MTLCompareFunctionLess;
    depthConfig.depthWriteEnabled = YES;
    id<MTLDepthStencilState> z = [device newDepthStencilStateWithDescriptor:depthConfig];
    require(z != nil, @"depth state");

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = color;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor =
        MTLClearColorMake(clear[0] / 255., clear[1] / 255., clear[2] / 255., clear[3] / 255.);
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionDontCare;
    pass.depthAttachment.clearDepth = 1;
    id<MTLBuffer> visibility = nil;
    if (indirect) {
        visibility = [device newBufferWithLength:24 options:MTLResourceStorageModeShared];
        require(visibility.contents != NULL, @"visibility storage");
        memset(visibility.contents, 0, 24);
        pass.visibilityResultBuffer = visibility;
        pass.colorAttachments[0].storeAction = MTLStoreActionUnknown;
        pass.depthAttachment.storeAction = MTLStoreActionUnknown;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    const uint32_t commands[] = {0, 3, 1, 0, 0, 3, 1, 0, 0, 0};
    const uint32_t elements[] = {0, 1, 2};
    id<MTLBuffer> args = indirect ? privateArgs(cb, commands, sizeof commands) : nil;
    id<MTLBuffer> indices = indirect ? privateArgs(cb, elements, sizeof elements) : nil;
    id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
    [r setRenderPipelineState:pipeline];
    [r setDepthStencilState:z];
    if (dynamic)
        [r setVertexBuffer:vertices offset:0 attributeStride:sizeof(Corner) atIndex:0];
    else
        [r setVertexBuffer:vertices offset:0 atIndex:0];
    [r setVertexTexture:tint atIndex:0];
    [r setVertexSamplerState:repeat atIndex:0];
    [r setFragmentTexture:image atIndex:0];
    [r setFragmentSamplerState:nearest atIndex:0];
    // The second pass at equal Z must be rejected before blending.
    if (indirect) {
        [r setDepthBias:0.25f slopeScale:0.0f clamp:0.0f];
        [r setDepthClipMode:MTLDepthClipModeClamp];
        [r setColorStoreAction:MTLStoreActionStore atIndex:0];
        [r setDepthStoreAction:MTLStoreActionDontCare];
        [r setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:8];
        [r drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32 indexBuffer:indices
              indexBufferOffset:0 indirectBuffer:args indirectBufferOffset:20];
        [r setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:16];
        [r drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:args indirectBufferOffset:4];
        [r setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
    } else {
        [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [r endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:color
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(Side, Side, 1)
                        toBuffer:read
               destinationOffset:0
          destinationBytesPerRow:Pitch
        destinationBytesPerImage:Bytes];
    [blit endEncoding];
    finish(cb);
    if (indirect) {
        const uint64_t *results = visibility.contents;
        require(results[0] == 0 && results[1] != 0 && results[2] == 0, @"visibility for the two indirect draws");
        puts("visibility indexed=visible repeated=occluded");
    }
    const uint8_t *pixels = read.contents;
    require(pixels != NULL, @"readback");
    unsigned max = 0, bad = 0;
    for (unsigned y = 0; y < Side; y++)
        for (unsigned x = 0; x < Side; x++) {
            const uint8_t *rgba = source[quadrant(x, y)], *bgra = pixels + y * Pitch + 4 * x;
            double alpha = rgba[3] / 255.;
            int expected[4] = {clear[2],
                               (int)lround(rgba[1] * shade[0][1] / 255. * alpha + clear[1] * (1 - alpha)),
                               (int)lround(rgba[0] * shade[0][0] / 255. * alpha + clear[0] * (1 - alpha)),
                               (int)lround(rgba[3] + clear[3] * (1 - alpha))};
            unsigned delta = 0;
            for (unsigned k = 0; k < 4; k++)
                delta = MAX(delta, (unsigned)abs(bgra[k] - expected[k]));
            if (delta > 1 || bgra[0] != clear[2]) {
                if (!bad)
                    fprintf(stderr, "first mismatch at %u,%u BGRA %u,%u,%u,%u expected %d,%d,%d,%d\n", x, y,
                            bgra[0], bgra[1], bgra[2], bgra[3], expected[0], expected[1], expected[2],
                            expected[3]);
                bad++;
            }
            max = MAX(max, delta);
        }
    printf("sampleRender pixels=%u mismatches=%u max_abs=%u\n", Side * Side, bad, max);
    return bad != 0;
}
// The second child closes first. Execution must follow creation order, with
// one clear, independent dynamic state and separate inline argument storage.
static int parallelRender(void) {
    NSError *error = nil;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [library newFunctionWithName:@"ready_parallel_vertex"];
    d.fragmentFunction = [library newFunctionWithName:@"ready_parallel_color"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    require(d.vertexFunction && d.fragmentFunction, @"parallel shader entries");
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
    require(pipeline != nil, error.localizedDescription ?: @"parallel pipeline");
    id<MTLTexture> output = texture(NULL, MTLPixelFormatBGRA8Unorm);
    id<MTLBuffer> read = [device newBufferWithLength:Bytes options:MTLResourceStorageModeShared];
    require(read != nil, @"parallel result buffer");
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = output;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    pass.colorAttachments[0].storeAction = MTLStoreActionUnknown;

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLParallelRenderCommandEncoder> parent = [cb parallelRenderCommandEncoderWithDescriptor:pass];
    id<MTLRenderCommandEncoder> first = [parent renderCommandEncoder];
    id<MTLRenderCommandEncoder> second = [parent renderCommandEncoder];
    require(parent && first && second && first != second, @"two parallel children");
    dispatch_group_t group = dispatch_group_create();
    dispatch_queue_t workers = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    dispatch_semaphore_t firstStarted = dispatch_semaphore_create(0);
    dispatch_semaphore_t secondDone = dispatch_semaphore_create(0);
    dispatch_group_async(group, workers, ^{
        @autoreleasepool {
            const float points[][2] = {{-1, 1}, {3, 1}, {-1, -3}};
            const float red[] = {1, 0, 0, 1};
            [first setRenderPipelineState:pipeline];
            [first setViewport:(MTLViewport){0, 0, 48, 64, 0, 1}];
            [first setScissorRect:(MTLScissorRect){0, 8, 64, 48}];
            [first setVertexBytes:points length:sizeof points atIndex:0];
            dispatch_semaphore_signal(firstStarted);
            [first setFragmentBytes:red length:sizeof red atIndex:0];
            [first drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            dispatch_semaphore_wait(secondDone, DISPATCH_TIME_FOREVER);
            [first endEncoding];
        }
    });
    dispatch_group_async(group, workers, ^{
        @autoreleasepool {
            const float green[] = {0, 1, 0, 1};
            const float points[][2] = {{0, 0}, {2, 0}, {0, 2}, {-1, -1}};
            const uint32_t indices[] = {0, 1, 2};
            id<MTLBuffer> index = [device newBufferWithBytes:indices length:sizeof indices
                                                     options:MTLResourceStorageModeShared];
            require(index != nil, @"parallel child index buffer");
            [second setRenderPipelineState:pipeline];
            [second setFragmentBytes:green length:sizeof green atIndex:0];
            dispatch_semaphore_wait(firstStarted, DISPATCH_TIME_FOREVER);
            [second setVertexBytes:points length:sizeof points atIndex:0];
            [second drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt32
                              indexBuffer:index indexBufferOffset:0];
            [second endEncoding];
        }
        dispatch_semaphore_signal(secondDone);
    });
    require(!dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)),
            @"parallel child recording deadline");
    [parent setColorStoreAction:MTLStoreActionStore atIndex:0];
    [parent endEncoding];

    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    require(blit != nil, @"parallel result blit");
    [blit copyFromTexture:output sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(Side, Side, 1) toBuffer:read destinationOffset:0
    destinationBytesPerRow:Pitch destinationBytesPerImage:Bytes];
    [blit endEncoding];
    finish(cb);
    const uint8_t *pixels = read.contents;
    require(pixels != NULL, @"parallel readback");
    const uint8_t bgra[][4] = {{0, 0, 255, 255}, {0, 255, 0, 255}, {255, 0, 0, 255}};
    unsigned hits[3] = {0}, bad = 0;
    for (unsigned y = 0; y < Side; ++y) {
        for (unsigned x = 0; x < Side; ++x) {
            unsigned expected = x >= 32 && y < 32 ? 1 : x < 48 && y >= 8 && y < 56 ? 0 : 2;
            const uint8_t *p = pixels + y * Pitch + 4 * x;
            if (!memcmp(p, bgra[expected], 4)) ++hits[expected];
            else if (!bad++)
                fprintf(stderr, "parallel mismatch (%u,%u) BGRA %u,%u,%u,%u expected %s\n", x, y,
                        p[0], p[1], p[2], p[3], expected == 1 ? "green" : expected == 0 ? "red" : "blue");
        }
    }
    printf("parallelRender pixels=%u red=%u green=%u blue=%u mismatches=%u\n",
           Side * Side, hits[0], hits[1], hits[2], bad);
    return bad ? 3 : 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        BOOL external = (getenv("READY_NATIVE_GPU_FD") || getenv("READY_NATIVE_LOCAL"));
        BOOL sourceMode = NO, draw = YES, dispatch = YES, dynamic = NO, indirect = NO;
        BOOL passes = NO, depth = NO, packets = NO, parallel = NO;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--require-ready")) {
                if (!external)
                    return 64;
            } else if (!strcmp(argv[i], "--source"))
                sourceMode = YES;
            else if (!strcmp(argv[i], "--parallel"))
                parallel = YES;
            else if (!strcmp(argv[i], "--pyrowave"))
                packets = YES;
            else if (!strcmp(argv[i], "--passes"))
                passes = YES;
            else if (!strcmp(argv[i], "--depth"))
                depth = YES;
            else if (!strcmp(argv[i], "--indirect"))
                indirect = YES;
            else if (!strcmp(argv[i], "--dynamic"))
                dynamic = YES;
            else if (!strcmp(argv[i], "--render"))
                dispatch = NO;
            else if (!strcmp(argv[i], "--compute"))
                draw = NO;
            else
                return 64;
        }
        if (packets && !external) return 64;
        if (!draw && !dispatch)
            return 64;
        if (external) {
            require(RNMConnect(), @"Ready renderer connection");
            device = RNMHostedDevice();
        } else
            device = MTLCreateSystemDefaultDevice();
        require(device != nil, @"device");
        queue = [device newCommandQueue];
        require(queue != nil, @"queue");
        NSString *base = [[[NSProcessInfo processInfo] arguments][0] stringByDeletingLastPathComponent];
        NSError *error = nil;
        if (sourceMode) {
            NSString *msl =
                [NSString stringWithContentsOfFile:[base stringByAppendingPathComponent:@"Sampling.metal"]
                                          encoding:NSUTF8StringEncoding
                                             error:&error];
            require(msl != nil, error.localizedDescription ?: @"shader source");
            MTLCompileOptions *options = [MTLCompileOptions new];
            options.languageVersion = MTLLanguageVersion3_0;
            library = [device newLibraryWithSource:msl options:options error:&error];
        } else {
            NSURL *url = [NSURL fileURLWithPath:[base stringByAppendingPathComponent:@"Sampling.metallib"]];
            library = [device newLibraryWithURL:url error:&error];
        }
        require(library != nil, error.localizedDescription ?: @"library");
        printf("sampling engine=%s device=%s library=%s\n", external ? "Ready" : "Apple",
               device.name.UTF8String, sourceMode ? "source" : "metallib");
        if (parallel) return parallelRender();
        id<MTLTexture> image = texture(source, MTLPixelFormatRGBA8Unorm);
        id<MTLSamplerState> nearest = sampler(NO);
        if (depth) depthAndBC();
        if (passes) vertexOnly();
        int failed = dispatch ? compute(image, nearest, indirect, passes) : 0;
        if (draw)
            failed += render(image, nearest, dynamic, indirect);
        if (packets && !failed) pyrowave();
        return failed ? 3 : 0;
    }
}
