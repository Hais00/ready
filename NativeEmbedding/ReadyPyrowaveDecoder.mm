// SPDX-License-Identifier: MIT
#import "ReadyPyrowaveDecoder.h"

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <memory>
#include <stdint.h>
#include <string.h>
#include <vector>

#include "pyrowave_metal.h"
#include "ReadyPyrowaveBlocks.hpp"
#include <new>
#include <cmath>

namespace {

// These fields are defined by the pinned PyroWave bitstream specification.
// The pinned Granite SDR RGB scaler uses full-range BT.709 (video/scaler.cpp).
constexpr unsigned kMaximumDimension = 8192;
constexpr unsigned kMaximumPixels = 8192 * 4320;
constexpr size_t kMaximumPacketBytes = 16 * 1024 * 1024;
constexpr unsigned kMinPyrowaveDimension = 128;
constexpr char kColorShader[] = R"METAL(
#include <metal_stdlib>
using namespace metal;

kernel void readyPyrowaveColor(texture2d<float, access::read> luma [[texture(0)]],
                               texture2d<float, access::sample> cb [[texture(1)]],
                               texture2d<float, access::sample> cr [[texture(2)]],
                               texture2d<float, access::write> dst [[texture(3)]],
                               uint2 p [[thread_position_in_grid]]) {
    if (p.x >= dst.get_width() || p.y >= dst.get_height()) {
        return;
    }
    constexpr sampler chroma(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 uv = (float2(p) + 0.5) / float2(dst.get_width(), dst.get_height());
    float y = luma.read(p).r;
    float u = cb.sample(chroma, uv).r - 0.5;
    float v = cr.sample(chroma, uv).r - 0.5;
    float3 rgb = float3(y + 1.5748 * v,
                        y - 0.187324 * u - 0.468124 * v,
                        y + 1.8556 * u);
    dst.write(float4(saturate(rgb), 1.0), p);
}
)METAL";

uint32_t readWord(const uint8_t *bytes) {
    return uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) |
           (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24);
}

struct FrameFormat {
    unsigned width;
    unsigned height;
    pyrowave_chroma_subsampling chroma;
};

bool inspectFrame(const uint8_t *data, size_t length, FrameFormat &format) {
    if (!data || length < 8 || length > kMaximumPacketBytes || length % 4 != 0) {
        return false;
    }
    const uint32_t geometry = readWord(data);
    const uint32_t metadata = readWord(data + 4);
    if ((geometry & 0x80000000u) == 0 || (metadata & 0xFB000000u) != 0) {
        return false;
    }
    format.width = (geometry & 0x3fffu) + 1;
    format.height = ((geometry >> 14) & 0x3fffu) + 1;
    format.chroma = metadata & (1u << 26) ? PYROWAVE_CHROMA_SUBSAMPLING_444
                                          : PYROWAVE_CHROMA_SUBSAMPLING_420;
    if (format.width < kMinPyrowaveDimension || format.height < kMinPyrowaveDimension ||
        format.width > kMaximumDimension || format.height > kMaximumDimension ||
        format.width * format.height > kMaximumPixels ||
        (format.chroma == PYROWAVE_CHROMA_SUBSAMPLING_420 &&
         ((format.width | format.height) & 1u) != 0)) {
        return false;
    }

    const uint32_t sequence = (geometry >> 28) & 7u;
    uint32_t blocks = 0;
    for (size_t offset = 8; offset < length; ++blocks) {
        if (length - offset < 8) {
            return false;
        }
        const uint32_t header = readWord(data + offset);
        const size_t bytes = ((header >> 16) & 0xfffu) * sizeof(uint32_t);
        if ((header & 0x80000000u) != 0 || ((header >> 28) & 7u) != sequence ||
            bytes < 8 || bytes > length - offset) {
            return false;
        }
        offset += bytes;
    }
    return blocks == (metadata & 0x00ffffffu);
}

// A slot belongs to a single Darwin worker or Linux output frame. Only
// prepare mutates it. A decode completes before its owner recycles it.
struct PreparedFrame {
    FrameFormat format{};
    id<MTLBuffer> payload = nil;
    id<MTLBuffer> offsets = nil;
    size_t bytes = 0;
    bool valid = false;

    bool reserve(id<MTLDevice> metal, size_t count, size_t length) {
        const size_t table = count * sizeof(uint32_t);
        if (!offsets || offsets.device != metal || offsets.length < table)
            offsets = [metal newBufferWithLength:table options:MTLResourceStorageModeShared];
        if (!payload || payload.device != metal || payload.length < length + 16) {
            // Small changes in complexity should not cause an allocation per frame.
            const size_t capacity = (length + 16 + 65535) & ~size_t(65535);
            payload = [metal newBufferWithLength:capacity options:MTLResourceStorageModeShared];
        }
        return offsets && payload;
    }
};

struct Decoder {
    id<MTLDevice> metal;
    id<MTLCommandQueue> queue;
    id<MTLComputePipelineState> colorPipeline;
    id<MTLTexture> planes[3];
    pyrowave_device pyroDevice = nullptr;
    pyrowave_decoder pyroDecoder = nullptr;
    FrameFormat current{};
    std::vector<uint32_t> alignedPacket;

    ~Decoder() {
        if (pyroDecoder) {
            pyrowave_decoder_destroy(pyroDecoder);
        }
        if (pyroDevice) {
            pyrowave_device_destroy(pyroDevice);
        }
    }

    id<MTLTexture> makeTexture(MTLPixelFormat pixelFormat, unsigned width, unsigned height) {
        MTLTextureDescriptor *descriptor = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:pixelFormat width:width height:height mipmapped:NO];
        descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        descriptor.storageMode = MTLStorageModePrivate;
        return [metal newTextureWithDescriptor:descriptor];
    }

    bool configure(FrameFormat format) {
        if (pyroDecoder && format.width == current.width && format.height == current.height &&
            format.chroma == current.chroma) {
            return true;
        }
        const bool half = format.chroma == PYROWAVE_CHROMA_SUBSAMPLING_420;
        id<MTLTexture> newPlanes[3];
        for (unsigned i = 0; i < 3; ++i) {
            const unsigned scale = half && i != 0 ? 2 : 1;
            newPlanes[i] = makeTexture(MTLPixelFormatR16Unorm, format.width / scale,
                                       format.height / scale);
            if (!newPlanes[i]) {
                return false;
            }
        }

        pyrowave_decoder_create_info info{};
        info.device = pyroDevice;
        info.width = int(format.width);
        info.height = int(format.height);
        info.chroma = format.chroma;
        pyrowave_decoder replacement = nullptr;
        if (pyrowave_decoder_create(&info, &replacement) != PYROWAVE_SUCCESS) {
            return false;
        }
        if (pyroDecoder) {
            pyrowave_decoder_destroy(pyroDecoder);
        }
        pyroDecoder = replacement;
        current = format;
        for (unsigned i = 0; i < 3; ++i) {
            planes[i] = newPlanes[i];
        }
        return true;
    }
};

}  // namespace

void *ReadyPyrowaveDecoderCreate(void *metalDevice) {
    @autoreleasepool {
        if (!metalDevice || !pyrowave_device_is_supported(metalDevice)) {
            return nullptr;
        }
        auto decoder = std::make_unique<Decoder>();
        decoder->metal = (__bridge id<MTLDevice>)metalDevice;
        decoder->queue = [decoder->metal newCommandQueue];
        id<MTLLibrary> library = [decoder->metal newLibraryWithSource:@(kColorShader)
                                                            options:nil error:nil];
        id<MTLFunction> function = [library newFunctionWithName:@"readyPyrowaveColor"];
        if (!decoder->queue || !function) {
            return nullptr;
        }
        decoder->colorPipeline = [decoder->metal newComputePipelineStateWithFunction:function
                                                                               error:nil];
        pyrowave_device_create_info info{};
        info.mtl_device = metalDevice;
        if (!decoder->colorPipeline ||
            pyrowave_device_create(&info, &decoder->pyroDevice) != PYROWAVE_SUCCESS) {
            return nullptr;
        }
        return decoder.release();
    }
}

void *ReadyPyrowaveDecoderDecode(void *opaqueDecoder, const void *data, size_t length) {
    return ReadyPyrowaveDecoderDecodeToTexture(opaqueDecoder, data, length, nullptr);
}

size_t ReadyPyrowavePrepare(void **slot, void *metalDevice, unsigned width, unsigned height, unsigned chroma,
                            const void *raw, size_t rawBytes, const void *meta, size_t metaBytes) {
    @autoreleasepool {
        if (!slot) return 0;
        if (!*slot) *slot = new (std::nothrow) PreparedFrame;
        auto *frame = static_cast<PreparedFrame *>(*slot);
        if (!frame) return SIZE_MAX;
        frame->valid = false;
#ifdef PYROWAVE_READY_PREPARED
        const size_t blocks = ReadyPyrowaveBlocks::count(width, height, chroma);
        size_t bytes = 0;
        if (!metalDevice || !raw ||
            !ReadyPyrowaveBlocks::measure(blocks, meta, metaBytes, rawBytes, bytes)) return 0;
        if (!frame->reserve((__bridge id<MTLDevice>)metalDevice, blocks, bytes)) return SIZE_MAX;
        uint8_t *payload = static_cast<uint8_t *>(frame->payload.contents);
        memset(payload + bytes, 0, 16);
        if (!ReadyPyrowaveBlocks::copy(payload, raw, bytes, meta, blocks,
                                        static_cast<uint32_t *>(frame->offsets.contents))) return 0;
        frame->bytes = bytes;
        frame->format = {width, height, chroma == 420 ? PYROWAVE_CHROMA_SUBSAMPLING_420
                                                     : PYROWAVE_CHROMA_SUBSAMPLING_444};
        frame->valid = true;
        return bytes + 8;
#else
        return SIZE_MAX;
#endif
    }
}

void ReadyPyrowaveRelease(void *slot) {
    delete static_cast<PreparedFrame *>(slot);
}

static void *decodeFrame(void *opaqueDecoder, const void *data, size_t length,
                         id<MTLTexture> destination, id<MTLDrawable> drawable,
                         PreparedFrame *frame = nullptr, double target = 0) {
    @autoreleasepool {
        auto *decoder = static_cast<Decoder *>(opaqueDecoder);
        FrameFormat format{};
        if (!decoder) return nullptr;
        if (frame) {
            if (!frame->valid || frame->bytes + 8 != length || data) return nullptr;
            format = frame->format;
        } else if (!inspectFrame(static_cast<const uint8_t *>(data), length, format)) {
            return nullptr;
        }
        if (!decoder->configure(format)) return nullptr;
        if (!frame) {
            // The public packet ABI also accepts unaligned callers.
            if ((uintptr_t(data) & (alignof(uint32_t) - 1)) != 0) {
                decoder->alignedPacket.resize(length / sizeof(uint32_t));
                memcpy(decoder->alignedPacket.data(), data, length);
                data = decoder->alignedPacket.data();
            }
            pyrowave_decoder_clear(decoder->pyroDecoder);
            if (pyrowave_decoder_push_packet(decoder->pyroDecoder, data, length) != PYROWAVE_SUCCESS ||
                !pyrowave_decoder_decode_is_ready(decoder->pyroDecoder, false)) return nullptr;
        }

        // The last color pass overwrites every pixel. A writable drawable of
        // the right size needs neither a temporary BGRA texture nor a blit.
        id<MTLTexture> result = destination;
        if (!result || result.device != decoder->metal || result.width != format.width ||
            result.height != format.height || result.pixelFormat != MTLPixelFormatBGRA8Unorm ||
            result.textureType != MTLTextureType2D || result.framebufferOnly ||
            (result.usage != MTLTextureUsageUnknown && !(result.usage & MTLTextureUsageShaderWrite))) {
            result = decoder->makeTexture(MTLPixelFormatBGRA8Unorm, format.width, format.height);
        }
        id<MTLCommandBuffer> batch = [decoder->queue commandBuffer];
        if (!result || !batch) {
            return nullptr;
        }
        pyrowave_gpu_buffers buffers{};
        for (unsigned i = 0; i < 3; ++i) {
            buffers.planes[i] = (__bridge void *)decoder->planes[i];
        }
        void *command = (__bridge void *)batch;
        pyrowave_result status;
#ifdef PYROWAVE_READY_PREPARED
        if (frame) {
            status = pyrowave_decoder_decode_gpu_buffer_prepared(decoder->pyroDecoder, command, &buffers,
                (__bridge void *)frame->offsets, (__bridge void *)frame->payload, frame->bytes);
        } else
#endif
        {
            status = pyrowave_decoder_decode_gpu_buffer(decoder->pyroDecoder, command, &buffers);
        }
        if (status != PYROWAVE_SUCCESS) return nullptr;

        id<MTLComputeCommandEncoder> color = [batch computeCommandEncoder];
        if (!color) {
            // The decoder retains this batch as the consumer of an upload slot.
            [batch commit];
            [batch waitUntilCompleted];
            return nullptr;
        }
        [color setComputePipelineState:decoder->colorPipeline];
        for (unsigned i = 0; i < 3; ++i) {
            [color setTexture:decoder->planes[i] atIndex:i];
        }
        [color setTexture:result atIndex:3];
        const NSUInteger columns = decoder->colorPipeline.threadExecutionWidth;
        const NSUInteger rows = decoder->colorPipeline.maxTotalThreadsPerThreadgroup / columns;
        [color dispatchThreads:MTLSizeMake(format.width, format.height, 1)
          threadsPerThreadgroup:MTLSizeMake(columns, rows, 1)];
        [color endEncoding];
        // Let Metal schedule scanout as soon as the color pass is done. Keep
        // the completion check for decoder errors and upload slot ownership.
        if (drawable && result == destination) {
            if (target > 0 && std::isfinite(target)) [batch presentDrawable:drawable atTime:target];
            else [batch presentDrawable:drawable];
        }
        [batch commit];
        [batch waitUntilCompleted];
        if (batch.status != MTLCommandBufferStatusCompleted) {
            return nullptr;
        }
        return (__bridge_retained void *)result;
    }
}

void *ReadyPyrowaveDecoderDecodeToTexture(void *decoder, const void *data, size_t length,
                                          void *destination) {
    return decodeFrame(decoder, data, length, (__bridge id<MTLTexture>)destination, nil);
}

void *ReadyPyrowaveDecoderDecodeToDrawable(void *decoder, const void *data, size_t length,
                                           void *drawable) {
    id<CAMetalDrawable> target = (__bridge id<CAMetalDrawable>)drawable;
    return decodeFrame(decoder, data, length, target.texture, target);
}

void *ReadyPyrowaveDecodeFrame(void *decoder, void *slot, const void *bytes, size_t length,
                               void *drawable, double target) {
    id<CAMetalDrawable> output = (__bridge id<CAMetalDrawable>)drawable;
    return decodeFrame(decoder, bytes, length, output.texture, output, static_cast<PreparedFrame *>(slot), target);
}

void ReadyPyrowaveDecoderDestroy(void *decoder) {
    @autoreleasepool {
        delete static_cast<Decoder *>(decoder);
    }
}
