// SPDX-License-Identifier: MIT
// Build against the pinned PyroWave Metal sources including the encoder.
// Exercise both paths on generated data without a window or an external GPU.
// From the repository root, set metal to <work>/pyrowave/pyrowave/metal and run:
//   xcrun clang++ -std=c++17 -O2 -fobjc-arc -INativeEmbedding -I"$metal" \
//     Engine/Host/DirectVulkan/tests/pyrowave-drawable.mm NativeEmbedding/ReadyPyrowaveDecoder.mm \
//     "$metal"/pyrowave_{common.mm,decoder.mm,encoder.mm,bitstream.cpp} \
//     -framework Metal -framework QuartzCore -framework Foundation -framework IOSurface -o /tmp/test-drawable
//   /tmp/test-drawable
#ifdef NDEBUG
#error Run the drawable test with assertions enabled.
#endif
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include "pyrowave_metal.h"
#include "ReadyPyrowaveDecoder.h"
#include <cassert>
#include <cstdio>
#include <vector>
#include <algorithm>
#include <utility>
static std::vector<uint8_t> pixels(id<MTLTexture> tex, id<MTLCommandQueue> queue) {
    const size_t stride = (tex.width * 4 + 255) & ~size_t(255);
    id<MTLBuffer> data = [tex.device newBufferWithLength:stride * tex.height
                                                 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> batch = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [batch blitCommandEncoder];
    [blit copyFromTexture:tex
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(tex.width, tex.height, 1)
                        toBuffer:data
               destinationOffset:0
          destinationBytesPerRow:stride
        destinationBytesPerImage:stride * tex.height];
    [blit endEncoding];
    [batch commit];
    [batch waitUntilCompleted];
    assert(batch.status == MTLCommandBufferStatusCompleted);
    std::vector<uint8_t> bytes;
    for (unsigned y = 0; y < tex.height; ++y) {
        const auto *p = static_cast<uint8_t *>(data.contents) + y * stride;
        bytes.insert(bytes.end(), p, p + 4 * tex.width);
    }
    return bytes;
}
int main() {
    @autoreleasepool {
        id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
        assert(gpu && gpu.hasUnifiedMemory);
        id<MTLCommandQueue> queue = [gpu newCommandQueue];
        pyrowave_device_create_info di{};
        di.mtl_device = (__bridge void *)gpu;
        pyrowave_device pyro = nullptr;
        assert(pyrowave_device_create(&di, &pyro) == PYROWAVE_SUCCESS);
        void *decoder = ReadyPyrowaveDecoderCreate(di.mtl_device);
        assert(decoder);
        for (auto extent : {std::pair{256, 144}, std::pair{1920, 1080}, std::pair{322, 202}})
            for (bool full : {false, true})
                @autoreleasepool {
                    const auto [width, height] = extent;
                    pyrowave_encoder_create_info ei{};
                    ei.device = pyro;
                    ei.width = width;
                    ei.height = height;
                    ei.chroma = full ? PYROWAVE_CHROMA_SUBSAMPLING_444 : PYROWAVE_CHROMA_SUBSAMPLING_420;
                    pyrowave_encoder encoder = nullptr;
                    assert(pyrowave_encoder_create(&ei, &encoder) == PYROWAVE_SUCCESS);
                    pyrowave_cpu_buffer input{};
                    input.width = width;
                    input.height = height;
                    input.format =
                        full ? PYROWAVE_CPU_BUFFER_FORMAT_YUV444P : PYROWAVE_CPU_BUFFER_FORMAT_YUV420P;
                    std::vector<uint8_t> planes[3];
                    for (int i = 0; i < 3; i++) {
                        int scale = (!full && i) ? 2 : 1;
                        planes[i].resize((width / scale) * (height / scale));
                        input.data[i] = planes[i].data();
                        input.row_stride_in_bytes[i] = width / scale;
                        input.plane_size_in_bytes[i] = planes[i].size();
                        for (int y = 0; y < height / scale; y++)
                            for (int x = 0; x < width / scale; x++)
                                planes[i][y * (width / scale) + x] =
                                    uint8_t(x * (i + 1) + 3 * y + 71 * i + ((x * y) >> 4));
                    }
                    pyrowave_rate_control rate{std::max(size_t(width) * height / 2, size_t(65536))};
                    assert(pyrowave_encoder_encode_cpu(encoder, &input, &rate) == PYROWAVE_SUCCESS);
                    const size_t capacity = 16 * 1024 * 1024;
                    std::vector<uint8_t> bytes(capacity + 1);
                    size_t count = 0;
                    assert(pyrowave_encoder_compute_num_packets(encoder, capacity, &count) ==
                               PYROWAVE_SUCCESS &&
                           count == 1);
                    pyrowave_packet packet{};
                    assert(pyrowave_encoder_packetize(encoder, &packet, capacity, &count, bytes.data() + 1,
                                                      capacity) == PYROWAVE_SUCCESS);
                    assert(count == 1 && packet.offset == 0 && packet.size <= capacity);
                    const auto *p = bytes.data() + 1;
                    id<MTLTexture> original =
                        (__bridge_transfer id<MTLTexture>)ReadyPyrowaveDecoderDecode(decoder, p, packet.size);
                    assert(original);
                    auto ref = pixels(original, queue);
                    assert(*std::max_element(ref.begin(), ref.end()) !=
                           *std::min_element(ref.begin(), ref.end()));
                    CAMetalLayer *layer = [CAMetalLayer layer];
                    layer.device = gpu;
                    layer.framebufferOnly = NO;
                    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
                    layer.drawableSize = CGSizeMake(width, height);
                    id<CAMetalDrawable> draw = [layer nextDrawable];
                    assert(draw);
                    id<MTLTexture> target = draw.texture;
                    fprintf(stderr, "Metal %dx%d chroma=%d usage=%lu\n", width, height, full ? 444 : 420,
                            (unsigned long)target.usage);
                    assert(!ReadyPyrowaveDecoderDecodeToTexture(decoder, p, packet.size - 1,
                                                                (__bridge void *)target));
                    id<MTLTexture> direct =
                        (__bridge_transfer id<MTLTexture>)ReadyPyrowaveDecoderDecodeToTexture(
                            decoder, p, packet.size, (__bridge void *)target);
                    assert(direct && direct == target);
                    assert(pixels(direct, queue) == ref);
                    auto *desc =
                        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                           width:width
                                                                          height:height
                                                                       mipmapped:NO];
                    desc.usage = MTLTextureUsageShaderRead;
                    id<MTLTexture> readonly = [gpu newTextureWithDescriptor:desc];
                    id<MTLTexture> fallback =
                        (__bridge_transfer id<MTLTexture>)ReadyPyrowaveDecoderDecodeToTexture(
                            decoder, p, packet.size, (__bridge void *)readonly);
                    assert(fallback && fallback != readonly && pixels(fallback, queue) == ref);
                    desc.usage = MTLTextureUsageShaderWrite;
                    desc.width = width + 1;
                    id<MTLTexture> resized = [gpu newTextureWithDescriptor:desc];
                    id<MTLTexture> mismatch =
                        (__bridge_transfer id<MTLTexture>)ReadyPyrowaveDecoderDecodeToTexture(
                            decoder, p, packet.size, (__bridge void *)resized);
                    assert(mismatch && mismatch != resized && pixels(mismatch, queue) == ref);
                    // A drawable that cannot take the color pass is left to
                    // the caller to blit. A compatible one is presented here.
                    CAMetalLayer *other = [CAMetalLayer layer];
                    other.device = gpu;
                    other.drawableSize = CGSizeMake(width + 1, height);
                    id<CAMetalDrawable> wrong = [other nextDrawable];
                    assert(wrong);
                    id<MTLTexture> copy =
                        (__bridge_transfer id<MTLTexture>)ReadyPyrowaveDecoderDecodeToDrawable(
                            decoder, p, packet.size, (__bridge void *)wrong);
                    assert(copy && copy != wrong.texture && pixels(copy, queue) == ref);
                    assert(!ReadyPyrowaveDecoderDecodeToDrawable(decoder, p, packet.size - 1,
                                                                 (__bridge void *)draw));
                    id<MTLTexture> presented =
                        (__bridge_transfer id<MTLTexture>)ReadyPyrowaveDecoderDecodeToDrawable(
                            decoder, p, packet.size, (__bridge void *)draw);
                    assert(presented == target);
                    pyrowave_encoder_destroy(encoder);
                }
        ReadyPyrowaveDecoderDestroy(decoder);
        pyrowave_device_destroy(pyro);
        puts("METAL_EQUIVALENCE_OK");
    }
}
