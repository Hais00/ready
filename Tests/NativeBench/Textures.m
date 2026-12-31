// SPDX-License-Identifier: GPL-3.0-only
// Offscreen subresource checks. No application, third-party data or shader required.
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

enum { Pitch = 256 };
static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static unsigned comparisons;
static void check(BOOL condition, NSString *reason) {
    if (condition) return;
    fprintf(stderr, "texture check failed: %s\n", reason.UTF8String);
    exit(2);
}
static void finish(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    check(cb.status == MTLCommandBufferStatusCompleted, cb.error.localizedDescription ?: @"command buffer");
}
static id<MTLTexture> texture(MTLTextureType type, MTLPixelFormat format, unsigned width, unsigned height,
                              unsigned length, BOOL privateTarget) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                 width:width
                                                                                height:height
                                                                             mipmapped:YES];
    d.textureType = type;
    d.arrayLength = length;
    d.storageMode = privateTarget ? MTLStorageModePrivate : MTLStorageModeShared;
    d.usage = privateTarget ? MTLTextureUsageRenderTarget : MTLTextureUsageShaderRead;
    id<MTLTexture> result = [device newTextureWithDescriptor:d];
    check(result && result.textureType == type && result.pixelFormat == format && result.arrayLength == length &&
              result.mipmapLevelCount == d.mipmapLevelCount,
          [NSString stringWithFormat:@"allocation type=%lu format=%lu", (unsigned long)type, (unsigned long)format]);
    return result;
}
static void compare(const uint8_t *actual, const uint8_t *expected, NSUInteger width) {
    for (NSUInteger i = 0; i < width; i++) {
        if (actual[i] != expected[i]) {
            fprintf(stderr, "mismatch at byte %lu, actual=%u expected=%u\n", (unsigned long)i, actual[i], expected[i]);
            exit(3);
        }
    }
    comparisons += width;
}
// These independent format widths guard against a shared layout calculation
// hiding a transport bug. For BC, unit is bytes per compressed 4x4 block.
typedef struct {
    MTLPixelFormat format;
    unsigned unit;
} Format;
static const Format plain[] = {
    {MTLPixelFormatR8Unorm, 1},         {MTLPixelFormatRG8Unorm, 2},   {MTLPixelFormatRGBA8Unorm, 4},
    {MTLPixelFormatRGBA8Unorm_sRGB, 4}, {MTLPixelFormatBGRA8Unorm, 4}, {MTLPixelFormatBGRA8Unorm_sRGB, 4},
    {MTLPixelFormatRGB10A2Unorm, 4},    {MTLPixelFormatR16Float, 2},   {MTLPixelFormatRG16Float, 4},
    {MTLPixelFormatRGBA16Float, 8},     {MTLPixelFormatR32Float, 4},   {MTLPixelFormatRG32Float, 8},
    {MTLPixelFormatRGBA32Float, 16}};
static const Format compressed[] = {
    {MTLPixelFormatBC1_RGBA, 8},       {MTLPixelFormatBC1_RGBA_sRGB, 8},      {MTLPixelFormatBC2_RGBA, 16},
    {MTLPixelFormatBC2_RGBA_sRGB, 16}, {MTLPixelFormatBC3_RGBA, 16},          {MTLPixelFormatBC3_RGBA_sRGB, 16},
    {MTLPixelFormatBC4_RUnorm, 8},     {MTLPixelFormatBC4_RSnorm, 8},         {MTLPixelFormatBC5_RGUnorm, 16},
    {MTLPixelFormatBC5_RGSnorm, 16},   {MTLPixelFormatBC6H_RGBFloat, 16},     {MTLPixelFormatBC6H_RGBUfloat, 16},
    {MTLPixelFormatBC7_RGBAUnorm, 16}, {MTLPixelFormatBC7_RGBAUnorm_sRGB, 16}};

static void formats(const Format *entries, unsigned count, BOOL bc) {
    const unsigned block = bc ? 4 : 1;
    for (unsigned i = 0; i < count; i++)
        @autoreleasepool {
            Format desc = entries[i];
            id<MTLTexture> t = texture(MTLTextureType2DArray, desc.format, 16, 16, 3, NO);
            for (unsigned level = 0; level < 5; level++) {
                unsigned dimension = 16u >> level;
                unsigned rows = (dimension + block - 1) / block, active = rows * desc.unit;
                size_t rowBytes = 0, rowCount = 0;
                check(RNMTextureLayout(desc.format, dimension, dimension, &rowBytes, &rowCount) && rowBytes == active &&
                          rowCount == rows,
                      @"pixel format layout");
                uint8_t src[Pitch * 16], dst[Pitch * 16];
                memset(src, 0xc3, sizeof src);
                memset(dst, 0x55, sizeof dst);
                for (unsigned row = 0; row < rows; row++)
                    for (unsigned j = 0; j < active; j++) {
                        // Keep uncompressed floating point patterns finite.
                        src[row * Pitch + j] = (uint8_t)((i * 13 + row * 5 + j * 7 + level * 11) % 112);
                    }
                MTLRegion region = MTLRegionMake2D(0, 0, dimension, dimension);
                [t replaceRegion:region
                      mipmapLevel:level
                            slice:2
                        withBytes:src
                      bytesPerRow:Pitch
                    bytesPerImage:Pitch * rows];
                [t getBytes:dst
                      bytesPerRow:Pitch
                    bytesPerImage:Pitch * rows
                       fromRegion:region
                      mipmapLevel:level
                            slice:2];
                for (unsigned row = 0; row < rows; row++)
                    compare(dst + row * Pitch, src + row * Pitch, active);
            }
            printf("format=%lu levels=5 slice=2 passed\n", (unsigned long)desc.format);
        }
}
static void singleMipRegion(void) {
    id<MTLTexture> texture2D = texture(MTLTextureType2D, MTLPixelFormatR8Unorm, 10, 7, 1, NO);
    uint8_t input[2][8] = {{1, 2, 3}, {4, 5, 6}}, output[2][8] = {0};
    MTLRegion area = MTLRegionMake2D(1, 1, 3, 2);
    [texture2D replaceRegion:area mipmapLevel:1 withBytes:input bytesPerRow:8];
    [texture2D getBytes:output bytesPerRow:8 fromRegion:area mipmapLevel:1];
    for (unsigned y = 0; y < 2; y++)
        compare(output[y], input[y], 3);
    puts("2D non-power-of-two R8 region in mip 1 passed");
}
static void mipmaps(void) {
    id<MTLTexture> src = texture(MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, 16, 8, 2, NO);
    id<MTLTexture> dst = texture(MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, 8, 4, 2, NO);
    const uint8_t colors[][4] = {{96, 255, 255, 255}, {128, 0, 0, 255}};
    for (unsigned s = 0; s < 2; s++) {
        uint8_t rgba[8][16][4];
        // Every 2x2 neighborhood averages to 96 or 128 in red. A nearest
        // neighbor or a duplicated level cannot produce the expected image.
        for (unsigned y = 0; y < 8; y++)
            for (unsigned x = 0; x < 16; x++) {
                memcpy(rgba[y][x], colors[s], 4);
                rgba[y][x][0] = 32 * s + 64 * (x % 2) + 128 * (y % 2);
            }
        [src replaceRegion:MTLRegionMake2D(0, 0, 16, 8)
               mipmapLevel:0
                     slice:s
                 withBytes:rgba
               bytesPerRow:64
             bytesPerImage:sizeof rgba];
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit generateMipmapsForTexture:src];
    // Match level one of the larger source with level zero of the destination.
    [blit copyFromTexture:src toTexture:dst];
    [blit endEncoding];
    finish(cb);
    for (unsigned s = 0; s < 2; s++)
        for (unsigned l = 0; l < 4; l++) {
            unsigned w = 8 >> l, h = MAX(1u, 4u >> l);
            uint8_t pixels[Pitch * 4] = {0};
            [dst getBytes:pixels
                  bytesPerRow:Pitch
                bytesPerImage:Pitch * h
                   fromRegion:MTLRegionMake2D(0, 0, w, h)
                  mipmapLevel:l
                        slice:s];
            for (unsigned y = 0; y < h; y++)
                for (unsigned x = 0; x < w; x++)
                    compare(pixels + y * Pitch + x * 4, colors[s], 4);
        }
    puts("mipmaps array slices=2 matched levels=4 passed");
}
static void cubes(void) {
    id<MTLTexture> source = texture(MTLTextureTypeCube, MTLPixelFormatRG8Unorm, 16, 16, 1, NO);
    id<MTLTexture> dest = texture(MTLTextureTypeCubeArray, MTLPixelFormatRG8Unorm, 16, 16, 2, NO);
    uint8_t values[8][8][2];
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 8; x++) {
            values[y][x][0] = x * 16 + y;
            values[y][x][1] = 255 - values[y][x][0];
        }
    [source replaceRegion:MTLRegionMake2D(0, 0, 8, 8)
              mipmapLevel:1
                    slice:5
                withBytes:values
              bytesPerRow:16
            bytesPerImage:sizeof values];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:source
              sourceSlice:5
              sourceLevel:1
             sourceOrigin:MTLOriginMake(1, 2, 0)
               sourceSize:MTLSizeMake(3, 2, 1)
                toTexture:dest
         destinationSlice:9
         destinationLevel:2
        destinationOrigin:MTLOriginMake(1, 1, 0)];
    [blit endEncoding];
    finish(cb);
    uint8_t pixels[2][8] = {0};
    [dest getBytes:pixels
          bytesPerRow:8
        bytesPerImage:sizeof pixels
           fromRegion:MTLRegionMake2D(1, 1, 3, 2)
          mipmapLevel:2
                slice:9];
    for (unsigned y = 0; y < 2; y++)
        compare(pixels[y], values[2 + y][1], 6);
    puts("cube face=5 level=1 to cube-array face=9 level=2 partial copy passed");
}
static void subresources(void) {
    id<MTLTexture> rgba = texture(MTLTextureType2DArray, MTLPixelFormatBGRA8Unorm, 64, 64, 3, YES);
    id<MTLTexture> depth = texture(MTLTextureType2DArray, MTLPixelFormatDepth32Float, 64, 64, 2, YES);
    id<MTLTexture> copy = texture(MTLTextureType2DArray, MTLPixelFormatBGRA8Unorm, 64, 64, 2, NO);
    const uint8_t bgra[4] = {32, 97, 163, 255};
    const float z = 0.625f;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = rgba;
    pass.colorAttachments[0].slice = 2;
    pass.colorAttachments[0].level = 1;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(bgra[2] / 255., bgra[1] / 255., bgra[0] / 255., 1);
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.slice = 1;
    pass.depthAttachment.level = 1;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    pass.depthAttachment.clearDepth = z;
    NSUInteger bytes = 32 * Pitch;
    id<MTLBuffer> data = [device newBufferWithLength:bytes * 2 options:MTLResourceStorageModeShared];
    check(data != nil, @"subresource readback buffer");
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [cb renderCommandEncoderWithDescriptor:pass];
    check(encoder != nil, @"subresource render pass");
    [encoder endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    MTLSize size = MTLSizeMake(32, 32, 1);
    MTLOrigin zero = MTLOriginMake(0, 0, 0);
    [blit copyFromTexture:rgba
                     sourceSlice:2
                     sourceLevel:1
                    sourceOrigin:zero
                      sourceSize:size
                        toBuffer:data
               destinationOffset:0
          destinationBytesPerRow:Pitch
        destinationBytesPerImage:bytes];
    [blit copyFromTexture:depth
                     sourceSlice:1
                     sourceLevel:1
                    sourceOrigin:zero
                      sourceSize:size
                        toBuffer:data
               destinationOffset:bytes
          destinationBytesPerRow:Pitch
        destinationBytesPerImage:bytes];
    [blit copyFromBuffer:data
               sourceOffset:0
          sourceBytesPerRow:Pitch
        sourceBytesPerImage:bytes
                 sourceSize:size
                  toTexture:copy
           destinationSlice:1
           destinationLevel:1
          destinationOrigin:zero];
    [blit endEncoding];
    finish(cb);
    const uint8_t *buffer = data.contents;
    check(buffer != NULL, @"subresource map");
    uint8_t pixels[32 * Pitch] = {0};
    [copy getBytes:pixels
          bytesPerRow:Pitch
        bytesPerImage:bytes
           fromRegion:MTLRegionMake2D(0, 0, 32, 32)
          mipmapLevel:1
                slice:1];
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++) {
            NSUInteger offset = y * Pitch + x * 4;
            compare(buffer + offset, bgra, 4);
            compare(buffer + bytes + offset, (const uint8_t *)&z, 4);
            compare(pixels + offset, bgra, 4);
        }
    puts("render mip=1 color slice=2 depth slice=1 and two-way blits passed");
}
static void views(void) {
    // Split a volume into physical z planes and verify a partial update
    // with padding between planes. The untouched texels must survive.
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                 width:4 height:4 mipmapped:NO];
    d.textureType = MTLTextureType3D;
    d.depth = 4;
    d.mipmapLevelCount = 2;
    d.usage = MTLTextureUsagePixelFormatView | MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> volume = [device newTextureWithDescriptor:d];
    check(volume && volume.depth == 4 && volume.arrayLength == 1, @"3D texture");
    uint8_t expected[256], actual[256], update[48];
    for (unsigned i = 0; i < sizeof expected; ++i) expected[i] = (uint8_t)(i * 13);
    for (unsigned i = 0; i < sizeof update; ++i) update[i] = (uint8_t)(5 + i * 7);
    MTLRegion all = MTLRegionMake3D(0, 0, 0, 4, 4, 4);
    [volume replaceRegion:all mipmapLevel:0 slice:0 withBytes:expected bytesPerRow:16 bytesPerImage:64];
    [volume replaceRegion:MTLRegionMake3D(1, 1, 1, 2, 2, 2)
              mipmapLevel:0 slice:0 withBytes:update bytesPerRow:8 bytesPerImage:24];
    for (unsigned z = 0; z < 2; z++)
        for (unsigned y = 0; y < 2; y++)
            memcpy(expected + (z + 1) * 64 + (y + 1) * 16 + 4, update + z * 24 + y * 8, 8);
    [volume getBytes:actual bytesPerRow:16 bytesPerImage:64 fromRegion:all mipmapLevel:0 slice:0];
    compare(actual, expected, sizeof expected);

    // 3D mip views use one slice, even when the mip has several z planes.
    id<MTLTexture> mip = [volume newTextureViewWithPixelFormat:d.pixelFormat textureType:MTLTextureType3D
                                                        levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 1)];
    check(mip && mip.width == 2 && mip.height == 2 && mip.depth == 2 && mip.arrayLength == 1, @"3D mip view");
    MTLRegion small = MTLRegionMake3D(0, 0, 0, 2, 2, 2);
    [mip replaceRegion:small mipmapLevel:0 slice:0 withBytes:update bytesPerRow:8 bytesPerImage:16];
    [volume getBytes:actual bytesPerRow:8 bytesPerImage:16 fromRegion:small mipmapLevel:1 slice:0];
    compare(actual, update, 32);

    d.textureType = MTLTextureType2DArray;
    d.depth = 1;
    d.arrayLength = 2;
    d.mipmapLevelCount = 2;
    d.usage = MTLTextureUsagePixelFormatView | MTLTextureUsageShaderRead;
    id<MTLTexture> parent = [device newTextureWithDescriptor:d];
    check(parent != nil, @"array with mip chain");
    MTLRegion sub = MTLRegionMake2D(0, 0, 2, 2);
    [parent replaceRegion:sub mipmapLevel:1 slice:1 withBytes:expected bytesPerRow:8 bytesPerImage:16];
    id<MTLTexture> view = [parent newTextureViewWithPixelFormat:d.pixelFormat textureType:MTLTextureType2D
                                                         levels:NSMakeRange(1, 1) slices:NSMakeRange(1, 1)];
    check(view && view.parentTexture == parent && view.parentRelativeLevel == 1 && view.parentRelativeSlice == 1 &&
          view.width == 2 && view.height == 2 && view.mipmapLevelCount == 1, @"2D array view");
    memset(actual, 0, sizeof actual);
    [view getBytes:actual bytesPerRow:8 fromRegion:sub mipmapLevel:0];
    compare(actual, expected, 16);
    [view replaceRegion:sub mipmapLevel:0 withBytes:update bytesPerRow:8];
    // Access hints must retain their targets and preserve the bytes.
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    check(blit != nil, @"texture optimization encoder");
    [blit optimizeContentsForGPUAccess:parent];
    [blit optimizeContentsForGPUAccess:parent slice:1 level:1];
    [blit optimizeContentsForCPUAccess:view];
    [blit optimizeContentsForCPUAccess:parent slice:1 level:1];
    [blit endEncoding];
    finish(cb);
    [parent getBytes:actual bytesPerRow:8 bytesPerImage:16 fromRegion:sub mipmapLevel:1 slice:1];
    compare(actual, update, 16);

    id<MTLTexture> whole = [parent newTextureViewWithPixelFormat:d.pixelFormat];
    check(whole && whole.arrayLength == 2 && whole.mipmapLevelCount == 2, @"full array view");
    MTLTextureSwizzleChannels swap = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen,
                                                                  MTLTextureSwizzleRed, MTLTextureSwizzleAlpha);
    const NSRange first = NSMakeRange(0, 1);
    id<MTLTexture> swapped = [view newTextureViewWithPixelFormat:d.pixelFormat textureType:MTLTextureType2D
                                                         levels:first slices:first swizzle:swap];
    id<MTLTexture> inherited = [swapped newTextureViewWithPixelFormat:d.pixelFormat];
    id<MTLTexture> identity = [swapped newTextureViewWithPixelFormat:d.pixelFormat textureType:MTLTextureType2D
                                                             levels:first slices:first swizzle:MTLTextureSwizzleChannelsDefault];
    check(swapped && inherited && identity && inherited.swizzle.red == MTLTextureSwizzleBlue &&
          identity.swizzle.red == MTLTextureSwizzleRed && identity.swizzle.blue == MTLTextureSwizzleBlue,
          @"nested explicit and inherited swizzles");
    if (@available(macOS 26.0, *)) {
        MTLTextureViewDescriptor *descriptor = [MTLTextureViewDescriptor new];
        id<MTLTexture> ordinary = [parent newTextureViewWithDescriptor:descriptor];
        check(ordinary && ordinary.textureType == descriptor.textureType && ordinary.pixelFormat == descriptor.pixelFormat &&
              ordinary.mipmapLevelCount == descriptor.levelRange.length && ordinary.parentRelativeSlice == descriptor.sliceRange.location,
              @"view descriptor defaults");
    }
    id<MTLTexture> cubes = texture(MTLTextureTypeCubeArray, MTLPixelFormatRGBA8Unorm, 8, 8, 2, NO);
    id<MTLTexture> cube = [cubes newTextureViewWithPixelFormat:cubes.pixelFormat textureType:MTLTextureTypeCube
                                                      levels:first slices:NSMakeRange(6, 6)];
    check(cube && cube.arrayLength == 1 && cube.parentRelativeSlice == 6, @"second cube");
    id<MTLTexture> face = [cube newTextureViewWithPixelFormat:cube.pixelFormat textureType:MTLTextureType2D
                                                     levels:first slices:NSMakeRange(5, 1)];
    check(face && face.parentTexture == cube && face.parentRelativeSlice == 5, @"last cube face");
    MTLTextureDescriptor *aspect = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                     width:16 height:16 mipmapped:NO];
    aspect.storageMode = MTLStorageModePrivate;
    aspect.usage = MTLTextureUsagePixelFormatView | MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> depthStencil = [device newTextureWithDescriptor:aspect];
    id<MTLTexture> stencil = [depthStencil newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
    check(stencil && stencil.pixelFormat == MTLPixelFormatX32_Stencil8 && stencil.parentTexture == depthStencil,
          @"stencil aspect view");

    MTLTextureDescriptor *linear = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                                                         width:64
                                                                               resourceOptions:MTLResourceStorageModeShared
                                                                                         usage:MTLTextureUsageShaderRead];
    NSUInteger alignment = [device minimumTextureBufferAlignmentForPixelFormat:linear.pixelFormat];
    check(alignment && alignment <= 65536, @"texture buffer alignment");
    id<MTLBuffer> data = [device newBufferWithLength:alignment + sizeof expected options:MTLResourceStorageModeShared];
    check(data && data.contents, @"linear storage");
    uint8_t *base = data.contents;
    memset(base, 0x7d, alignment);
    memcpy(base + alignment, expected, sizeof expected);
    id<MTLTexture> texels = [data newTextureWithDescriptor:linear offset:alignment bytesPerRow:sizeof expected];
    check(texels && texels.buffer == data && texels.bufferOffset == alignment, @"buffer view");
    [texels getBytes:actual bytesPerRow:sizeof actual fromRegion:MTLRegionMake1D(0, 64) mipmapLevel:0];
    compare(actual, expected, sizeof expected);
    [texels replaceRegion:MTLRegionMake1D(4, 12) mipmapLevel:0 withBytes:update bytesPerRow:sizeof update];
    memcpy(expected + 16, update, sizeof update);
    compare(base + alignment, expected, sizeof expected);
    for (NSUInteger i = 0; i < alignment; ++i) check(base[i] == 0x7d, @"linear view guard bytes");
    puts("3D subvolumes, bidirectional mip/slice views and offset buffer views passed");
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setbuf(stdout, NULL);
        BOOL external = (getenv("READY_NATIVE_GPU_FD") || getenv("READY_NATIVE_LOCAL"));
        unsigned cases = 0;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--require-ready")) {
                if (!external) return 64;
            } else if (!strcmp(argv[i], "--formats"))
                cases |= 1;
            else if (!strcmp(argv[i], "--bc"))
                cases |= 2;
            else if (!strcmp(argv[i], "--mips"))
                cases |= 4;
            else if (!strcmp(argv[i], "--cube"))
                cases |= 8;
            else if (!strcmp(argv[i], "--blit"))
                cases |= 16;
            else if (!strcmp(argv[i], "--views"))
                cases |= 32;
            else
                return 64;
        }
        if (external) {
            check(RNMConnect(), @"Ready renderer channel");
            device = RNMHostedDevice();
        } else
            device = MTLCreateSystemDefaultDevice();
        check(device != nil, @"Metal device");
        queue = [device newCommandQueue];
        check(queue != nil, @"queue");
        BOOL bc = device.supportsBCTextureCompression;
        printf("textures engine=%s device=%s BC=%d\n", external ? "Ready" : "Apple", device.name.UTF8String, bc);
        if (!cases) cases = 63;
        if (cases & 1) {
            singleMipRegion();
            formats(plain, sizeof plain / sizeof *plain, NO);
        }
        if (cases & 2) {
            if (bc)
                formats(compressed, sizeof compressed / sizeof *compressed, YES);
            else {
                puts("BC unsupported, skipped");
                if (cases == 2) return 77;
            }
        }
        if (cases & 4) mipmaps();
        if (cases & 8) cubes();
        if (cases & 16) subresources();
        if (cases & 32) views();
        printf("matchedBytes=%u\n", comparisons);
    }
    return 0;
}
