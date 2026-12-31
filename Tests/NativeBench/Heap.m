// SPDX-License-Identifier: GPL-3.0-only
// Offscreen. No game, driver discovery, window, presentation or store session.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"

enum { Width = 64, Prefix = 4 };
static void require(BOOL ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "Heap test failed at %s\n", what);
        exit(1);
    }
}
static id<MTLHeap> makeHeap(id<MTLDevice> device, MTLHeapType type, MTLStorageMode storage, NSUInteger size) {
    MTLHeapDescriptor *d=[MTLHeapDescriptor new];
    d.type=type;
    d.storageMode=storage;
    d.size=size;
    id<MTLHeap> heap=[device newHeapWithDescriptor:d];
    require(heap && heap.type==type && heap.storageMode==storage && heap.size>=size,"heap creation");
    return heap;
}
static void complete(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    require(cb.status==MTLCommandBufferStatusCompleted,"GPU completion");
}

// Repeat with the first command already committed behind an event.
// Its readback must finish before the second writes the same heap bytes.
static void recordedAliases(id<MTLDevice> device, id<MTLCommandQueue> queue, BOOL committed) {
    enum { Pitch = 256, Height = 16, ImageBytes = Pitch * Height };
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                width:Pitch/4 height:Height mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageShaderRead;
    MTLSizeAndAlign layout = [device heapTextureSizeAndAlignWithDescriptor:d];
    require(layout.size >= ImageBytes && layout.align, "recorded alias layout");
    id<MTLHeap> heap = makeHeap(device, MTLHeapTypeAutomatic, MTLStorageModePrivate, layout.size);
    uint8_t bytes[2 * ImageBytes];
    for (unsigned i = 0; i < sizeof(bytes); ++i) bytes[i] = (uint8_t)(i * 13 + (i / ImageBytes) * 67);
    id<MTLBuffer> src = [device newBufferWithBytes:bytes length:sizeof(bytes) options:MTLResourceStorageModeShared];
    id<MTLBuffer> dst = [device newBufferWithLength:sizeof(bytes) options:MTLResourceStorageModeShared];
    require(src && dst && dst.contents, "recorded alias buffers");
    id<MTLSharedEvent> gate = committed ? [device newSharedEvent] : nil;
    id<MTLCommandBuffer> cb = [queue commandBuffer], first = nil;
    if (committed) {
        require(gate != nil, "alias gate");
        [cb encodeWaitForEvent:gate value:1];
    }
    id<MTLTexture> images[2];
    for (unsigned pass = 0; pass < 2; ++pass) {
        images[pass] = [heap newTextureWithDescriptor:d];
        require(images[pass] && images[pass].heap == heap && heap.usedSize == layout.size, "recorded image allocation");
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:src sourceOffset:pass * ImageBytes sourceBytesPerRow:Pitch sourceBytesPerImage:ImageBytes
                  sourceSize:MTLSizeMake(Pitch / 4, Height, 1) toTexture:images[pass] destinationSlice:0 destinationLevel:0
           destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit copyFromTexture:images[pass] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(Pitch / 4, Height, 1) toBuffer:dst destinationOffset:pass * ImageBytes
       destinationBytesPerRow:Pitch destinationBytesPerImage:ImageBytes];
        [blit endEncoding];
        if (!pass) {
            [images[pass] makeAliasable];
            if (committed) {
                first = cb;
                [first commit];
                [first waitUntilScheduled];
                cb = [queue commandBuffer];
            }
        }
    }
    require(images[0] != images[1] && images[0].isAliasable && !images[1].isAliasable, "distinct alias objects");
    if (committed) {
        require(!gate.signaledValue && first.status < MTLCommandBufferStatusCompleted, "queued alias producer");
        gate.signaledValue = 1;
        [first waitUntilCompleted];
        require(first.status == MTLCommandBufferStatusCompleted, "first alias completion");
    }
    complete(cb);
    require(!memcmp(bytes, dst.contents, sizeof(bytes)), "ordered alias bytes");
    printf("%s automatic heap alias: both ordered readbacks passed\n", committed ? "Committed" : "Recorded");
}

// Memory layouts representative of a 1080p post-processing chain.
// Never assume a linear byte count is also the GPU allocation size.
static void frameHeaps(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    typedef struct {
        MTLPixelFormat format;
        unsigned width, height, levels, heapBytes;
    } FrameImage;
    const FrameImage images[] = {
        {MTLPixelFormatRGBA16Float, 1920, 1080, 5, 35586048},
        {MTLPixelFormatRG11B10Float, 1920, 1080, 1, 25624576},
        {MTLPixelFormatRGBA8Unorm_sRGB, 1920, 1080, 1, 11796480},
        {MTLPixelFormatRGBA8Unorm_sRGB, 960, 540, 4, 11796480},
    };
    for (unsigned i = 0; i < sizeof(images)/sizeof(*images); ++i) @autoreleasepool {
        const FrameImage f = images[i];
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f.format
                                                                                    width:f.width height:f.height mipmapped:NO];
        d.textureType = MTLTextureType2DArray;
        d.storageMode = MTLStorageModePrivate;
        d.mipmapLevelCount = f.levels;
        d.hazardTrackingMode = MTLHazardTrackingModeTracked;
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite |
                  MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
        MTLSizeAndAlign fit = [device heapTextureSizeAndAlignWithDescriptor:d];
        printf("frame image fmt=%lu %ux%u levels=%u heap=%u size=%lu align=%lu\n",
               (unsigned long)f.format, f.width, f.height, f.levels, f.heapBytes,
               (unsigned long)fit.size, (unsigned long)fit.align);
        require(fit.size && fit.align && fit.size <= f.heapBytes, "frame image layout");
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.storageMode = d.storageMode;
        hd.hazardTrackingMode = d.hazardTrackingMode;
        hd.size = f.heapBytes;
        id<MTLHeap> heap = [device newHeapWithDescriptor:hd];
        require(heap != nil, "frame image heap");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBuffer> result = [device newBufferWithLength:3*256 options:MTLResourceStorageModeShared];
        require(result != nil, "frame samples");
        for (unsigned round = 0; round < 3; ++round) {
            id<MTLTexture> tex = [heap newTextureWithDescriptor:d];
            require(tex != nil && tex.heap == heap, "frame image reuse");
            id<MTLTexture> view = [tex newTextureViewWithPixelFormat:f.format textureType:MTLTextureType2D
                                                               levels:NSMakeRange(f.levels - 1, 1)
                                                               slices:NSMakeRange(0, 1)];
            require(view != nil, "frame image view");
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = view;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(round == 0, round == 1, round == 2, 1.);
            id<MTLRenderCommandEncoder> render = [cb renderCommandEncoderWithDescriptor:pass];
            require(render != nil, "frame image clear");
            [render endEncoding];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromTexture:view sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(1, 1, 1) toBuffer:result destinationOffset:round*256
          destinationBytesPerRow:256 destinationBytesPerImage:256];
            [blit endEncoding];
            if (round < 2) [tex makeAliasable];
        }
        complete(cb);
        const uint8_t *base = result.contents;
        require(base != NULL, "frame image result");
        for (unsigned round = 0; round < 3; ++round) {
            const uint8_t *pixel = base + round * 256;
            if (f.format == MTLPixelFormatRGBA16Float) {
                uint16_t rgba[4];
                memcpy(rgba, pixel, sizeof rgba);
                for (unsigned k = 0; k < 4; k++)
                    require(rgba[k] == ((k == round || k == 3) ? 0x3c00 : 0), "RGBA16Float frame color");
            } else if (f.format == MTLPixelFormatRG11B10Float) {
                uint32_t rg11b10;
                memcpy(&rg11b10, pixel, sizeof rg11b10);
                const uint32_t channels[] = {15u << 6, 15u << 17, 15u << 27};
                require(rg11b10 == channels[round], "RG11B10Float frame color");
            } else {
                for (unsigned k = 0; k < 4; k++)
                    require(pixel[k] == ((k == round || k == 3) ? 0xff : 0), "sRGB frame color");
            }
        }
    }
    puts("12 frame image clear and readback checks passed");
}

static void mappedUpdates(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLLibrary> library, BOOL inHeap) {
    enum { Window = 32 * 1024 * 1024, Size = Window + 3 * 4096 + 15 };
    MTLSizeAndAlign fit = [device heapBufferSizeAndAlignWithLength:Size options:MTLResourceStorageModeShared];
    require(fit.size >= Size && fit.align, "mapped window layout");
    id<MTLHeap> heap = inHeap ? makeHeap(device, MTLHeapTypeAutomatic, MTLStorageModeShared, fit.size) : nil;
    id<MTLBuffer> data = inHeap ? [heap newBufferWithLength:Size options:MTLResourceStorageModeShared]
                                : [device newBufferWithLength:Size options:MTLResourceStorageModeShared];
    uint32_t *words = data.contents;
    require(words != NULL, "mapped heap buffer");
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline =
        [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"ready_heap_pages"] error:&error];
    require(pipeline != nil, "mapped update pipeline");
    const unsigned indices[] = {7, 1024 + 1, Window / 4 - 1, Window / 4, Size / 4 - 1};
    uint32_t previous[5] = {0};
    for (unsigned i = 0; i < 10; ++i) @autoreleasepool {
        unsigned k = i % 5;
        words[3] = 0x62a81500 + i;
        uint32_t p[] = {indices[k], 0x51c30a73};
        previous[k] = words[3] ^ p[1];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:pipeline];
        [e setBuffer:data offset:0 atIndex:0];
        [e setBytes:p length:sizeof p atIndex:1];
        [e dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [e endEncoding];
        complete(cb);
        for (unsigned j = 0; j < 5; j++) if (i >= j)
            require(words[indices[j]] == previous[j], "sparse mapped update");
    }
    // Revert a CPU edit to the previous GPU value. A stale mirror would
    // consider the output unchanged, leaving the CPU edit visible. Also
    // dirty both sides of the 32 MiB boundary in the same upload batch.
    const uint32_t tail = indices[4];
    const uint32_t expected = previous[4];
    words[3] ^= 0x80404080;
    words[tail] = ~expected;
    words[Window / 4 - 1] = 0x12345678;
    words[Window / 4] = 0x87654321;
    uint32_t restore[] = {tail, words[3] ^ expected};
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:pipeline];
    [e setBuffer:data offset:0 atIndex:0];
    [e setBytes:restore length:sizeof restore atIndex:1];
    [e dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
    [e endEncoding];
    complete(cb);
    require(words[tail] == expected && words[Window / 4 - 1] == 0x12345678 &&
            words[Window / 4] == 0x87654321, "cross-window batch and GPU reversion");
    printf("%s preserved cross-window edits and GPU reversion over 32 MiB and a partial tail\n",
           inHeap ? "Mapped heap" : "Device-local staging");
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setbuf(stdout, NULL);
        BOOL pressure = argc == 3 && !strcmp(argv[2], "--frame-heaps");
        BOOL external = (argc == 2 || pressure) && !strcmp(argv[1], "--require-ready");
        if (argc!=1+external+pressure || external!=!!(getenv("READY_NATIVE_GPU_FD") || getenv("READY_NATIVE_LOCAL"))) return 64;
        if (external) require(RNMConnect(),"renderer channel");
        id<MTLDevice> device=external?RNMHostedDevice():MTLCreateSystemDefaultDevice();
        require(device && device.argumentBuffersSupport==MTLArgumentBuffersTier2 &&
                device.maxArgumentBufferSamplerCount>0,"tier and sampler capacity");
        id<MTLCommandQueue> queue=[device newCommandQueue];
        require(queue != nil, "queue");
        if (external) {
            recordedAliases(device, queue, NO);
            recordedAliases(device, queue, YES);
        }
        if (pressure) frameHeaps(device, queue);
        NSString *dir=[@(argv[0]) stringByDeletingLastPathComponent];
        NSURL *url=[NSURL fileURLWithPath:[dir stringByAppendingPathComponent:@"Heap.metallib"]];
        NSError *error=nil;
        id<MTLLibrary> lib=[device newLibraryWithURL:url error:&error];
        require(lib!=nil,"library");
        if (pressure) {
            mappedUpdates(device, queue, lib, YES);
            mappedUpdates(device, queue, lib, NO);
        }
        id<MTLFunction> fn=[lib newFunctionWithName:@"ready_heap"];
        require(fn!=nil,"kernel");
        id<MTLComputePipelineState> pipeline=[device newComputePipelineStateWithFunction:fn error:&error];
        require(pipeline!=nil,"pipeline");

        NSUInteger length=(Width+Prefix)*sizeof(uint32_t);
        MTLSizeAndAlign buf=[device heapBufferSizeAndAlignWithLength:length options:MTLResourceStorageModeShared];
        require(buf.size>=length && buf.align && !(buf.align&(buf.align-1)),"buffer layout");
        id<MTLHeap> placement=makeHeap(device,MTLHeapTypePlacement,MTLStorageModeShared,MAX((NSUInteger)65536,buf.size+buf.align));
        id<MTLBuffer> terms=[placement newBufferWithLength:length options:MTLResourceStorageModeShared offset:buf.align];
        require(terms && terms.heap==placement && terms.heapOffset==buf.align && terms.contents && terms.gpuAddress,
                "placed shared buffer");
        MTLTextureDescriptor *d=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                width:Width height:1 mipmapped:NO];
        d.usage=MTLTextureUsageShaderRead;
        d.storageMode=MTLStorageModePrivate;
        MTLSizeAndAlign tex=[device heapTextureSizeAndAlignWithDescriptor:d];
        require(tex.size && tex.align && !(tex.align&(tex.align-1)),"texture layout");
        id<MTLHeap> automatic=makeHeap(device,MTLHeapTypeAutomatic,MTLStorageModePrivate,MAX((NSUInteger)65536,tex.size*2));
        NSUInteger available=[automatic maxAvailableSizeWithAlignment:tex.align];
        id<MTLTexture> texture=[automatic newTextureWithDescriptor:d];
        require(texture && texture.heap==automatic && automatic.usedSize &&
                [automatic maxAvailableSizeWithAlignment:tex.align]<available,"heap texture and statistics");
        MTLSamplerDescriptor *sd=[MTLSamplerDescriptor new];
        sd.supportArgumentBuffers=YES;
        sd.minFilter=sd.magFilter=MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> sampler=[device newSamplerStateWithDescriptor:sd];
        require(sampler!=nil,"indirect sampler");
        MTLResourceID texID=texture.gpuResourceID, sampID=sampler.gpuResourceID;
        uint64_t ids[3]={terms.gpuAddress+Prefix*sizeof(uint32_t),0,0};
        _Static_assert(sizeof(MTLResourceID)==sizeof(uint64_t),"unexpected Metal ABI");
        memcpy(ids+1,&texID,sizeof texID);
        memcpy(ids+2,&sampID,sizeof sampID);
        require(ids[1] && ids[2],"live resource IDs");
        id<MTLBuffer> table=[device newBufferWithBytes:ids length:sizeof ids options:MTLResourceStorageModeShared];
        id<MTLBuffer> out=[device newBufferWithLength:Width*4 options:MTLResourceStorageModeShared];
        uint8_t bytes[Width*4]={0};
        for(unsigned i=0;i<Width;i++){bytes[4*i]=(uint8_t)(i*11+23);bytes[4*i+3]=255;}
        id<MTLBuffer> colors=[device newBufferWithBytes:bytes length:sizeof bytes options:MTLResourceStorageModeShared];
        require(queue && table && out && colors,"shared resources");
        id<MTLCommandBuffer> init=[queue commandBuffer];
        id<MTLBlitCommandEncoder> blit=[init blitCommandEncoder];
        [blit copyFromBuffer:colors sourceOffset:0 sourceBytesPerRow:sizeof bytes sourceBytesPerImage:sizeof bytes
                     sourceSize:MTLSizeMake(Width,1,1) toTexture:texture destinationSlice:0 destinationLevel:0
              destinationOrigin:MTLOriginMake(0,0,0)];
        [blit endEncoding];
        complete(init);
        for(unsigned pass=0;pass<2;pass++) @autoreleasepool {
            uint32_t *p=terms.contents;
            for(unsigned i=0;i<Width;i++)p[Prefix+i]=0xADD0000u+pass*1000u+i*31u;
            id<MTLCommandBuffer> cb=[queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder=[cb computeCommandEncoder];
            [encoder setComputePipelineState:pipeline];
            [encoder setBuffer:table offset:0 atIndex:0];
            [encoder setBuffer:out offset:0 atIndex:1];
            if (pass) {
                [encoder useHeap:automatic];
                [encoder useHeap:placement];
            } else {
                [encoder useResource:texture usage:MTLResourceUsageRead | MTLResourceUsageSample];
                [encoder useResource:terms usage:MTLResourceUsageRead];
            }
            [encoder dispatchThreadgroups:MTLSizeMake(2,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
            [encoder endEncoding];
            complete(cb);
            uint32_t *result=out.contents;
            require(result!=NULL,"mapped results");
            for(unsigned i=0;i<Width;i++)
                require(result[i]==((0xADD0000u+pass*1000u+i*31u)^bytes[4*i]),"indirect shader result");
        }
        // Keep the indirectly referenced objects alive past GPU completion.
        printf("Heap and indirect bindings passed on %s, 128 values, sampler=%s, texels=%lu, bytes=%lu\n",
               device.name.UTF8String, sampler ? "bound":"missing",
               (unsigned long)texture.width,(unsigned long)terms.length);
    }
    return 0;
}
