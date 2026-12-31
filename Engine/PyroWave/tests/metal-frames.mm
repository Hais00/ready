// SPDX-License-Identifier: GPL-3.0-only
// Consume only the synthetic fixtures emitted by tests/readback.cpp.
#import <Metal/Metal.h>
#include "ReadyPyrowaveDecoder.h"
#import <QuartzCore/CAMetalLayer.h>
#include "ReadyPyrowaveBlocks.hpp"
#include "pyrowave_bitstream.hpp"
#include <cstdlib>
#include <pthread/qos.h>
#include <time.h>
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>
#ifdef NDEBUG
#error Enable assertions for this test
#endif

using Bytes = std::vector<uint8_t>;

static Bytes readFile(const std::string &name)
{
    std::ifstream in(name, std::ios::binary | std::ios::ate);
    assert(in && in.tellg() > 0 && in.tellg() <= (16 << 20));
    Bytes data(size_t(in.tellg()));
    in.seekg(0);
    in.read((char *)data.data(), data.size());
    assert(in.good());
    return data;
}

static Bytes pixels(id<MTLCommandQueue> queue, id<MTLTexture> tex, unsigned width, unsigned height)
{
    assert(tex && tex.width == width && tex.height == height && tex.pixelFormat == MTLPixelFormatBGRA8Unorm);
    const size_t stride = (width * 4 + 255) & ~size_t(255);
    id<MTLBuffer> buffer = [tex.device newBufferWithLength:stride * height options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> batch = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [batch blitCommandEncoder];
    assert(buffer && blit);
    [blit copyFromTexture:tex
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(width, height, 1)
                        toBuffer:buffer
               destinationOffset:0
          destinationBytesPerRow:stride
        destinationBytesPerImage:stride * height];
    [blit endEncoding];
    [batch commit];
    [batch waitUntilCompleted];
    assert(batch.status == MTLCommandBufferStatusCompleted);
    Bytes out;
    out.reserve(width * height * 4);
    for (unsigned y = 0; y < height; ++y) {
        const auto *line = (const uint8_t *)buffer.contents + y * stride;
        out.insert(out.end(), line, line + width * 4);
    }
    return out;
}

// Alternate which decoder path goes first. A shared drawable and a
// pre-generated Vulkan payload isolate the Mac side of the pipeline.
// Exclude nextDrawable, encoding, PCIe and disk access from both timings.
static void compare(void *decoder, void **slot, id<MTLDevice> device, unsigned w, unsigned h, unsigned chroma,
                    const Bytes &raw, const Bytes &meta, const Bytes &packet, unsigned repeat)
{
    PyroWave::BlockLayout layout;
    assert(layout.init(
        w, h, chroma == 420 ? PyroWave::ChromaSubsampling::Chroma420 : PyroWave::ChromaSubsampling::Chroma444));
    Bytes legacy(16 << 20);
    PyroWave::Packet info{};
    auto *layer = [CAMetalLayer layer];
    layer.device = device;
    layer.framebufferOnly = NO;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.displaySyncEnabled = NO;
    layer.drawableSize = CGSizeMake(w, h);
    const auto now = [] { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); };
    for (unsigned j = 0; j < repeat + 8; ++j) {
        for (unsigned k = 0; k < 2; ++k)
            @autoreleasepool {
                id<CAMetalDrawable> draw = [layer nextDrawable];
                assert(draw);
                const unsigned direct = k ^ (j & 1);
                const auto first = now();
                if (direct) {
                    assert(ReadyPyrowavePrepare(slot, (__bridge void *)device, w, h, chroma, raw.data(), raw.size(),
                                                meta.data(), meta.size()) == packet.size());
                } else {
                    assert(PyroWave::compute_num_packets(layout, meta.data(), legacy.size()) == 1);
                    assert(PyroWave::packetize(layout, &info, legacy.size(), legacy.data(), legacy.size(), meta.data(),
                                               raw.data()) == 1);
                    assert(info.offset == 0 && info.size == packet.size());
                }
                const auto middle = now();
                id<MTLTexture> output = (__bridge_transfer id<MTLTexture>)ReadyPyrowaveDecodeFrame(
                    decoder, direct ? *slot : nullptr, direct ? nullptr : legacy.data(), packet.size(),
                    (__bridge void *)draw, 0);
                const auto last = now();
                assert(output && output == draw.texture);
                if (!direct && !j) assert(std::equal(packet.begin(), packet.end(), legacy.begin()));
                if (j >= 8)
                    std::printf("%u,%u,%u,%zu,%u,%u,%llu,%llu,%llu\n", w, h, chroma, packet.size(), j - 8, direct,
                                middle - first, last - middle, last - first);
            }
    }
}

int main(int argc, char **argv)
{
    assert(argc > 1);
    const auto *requested = std::getenv("READY_TEST_METAL_ITERATIONS");
    const auto repeat = requested ? std::strtoul(requested, nullptr, 10) : 0;
    assert(repeat <= 2000);
    if (repeat) {
        assert(!pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0));
        puts("width,height,chroma,bytes,iteration,direct,pack_ns,decode_ns,total_ns");
    }
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        assert(device && device.hasUnifiedMemory);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        void *metal = (__bridge void *)device;
        void *decoder = ReadyPyrowaveDecoderCreate(metal);
        assert(decoder);
        void *slots[3]{};
        size_t tested = 0;
        for (int i = 1; i < argc; ++i)
            @autoreleasepool {
                std::string name = argv[i];
                assert(name.size() > 7 && name.substr(name.size() - 7) == ".packet");
                name.resize(name.size() - 7);
                auto packet = readFile(name + ".packet"), raw = readFile(name + ".raw"),
                     meta = readFile(name + ".meta");
                const auto dimensions = ReadyPyrowaveBlocks::word(packet.data(), 0);
                unsigned w = (dimensions & 16383) + 1, h = ((dimensions >> 14) & 16383) + 1;
                const unsigned chroma = packet[7] & 4 ? 444 : 420;
                auto **slot = &slots[i % 3];
                const auto prepare = [&] {
                    return ReadyPyrowavePrepare(slot, metal, w, h, chroma, raw.data(), raw.size(), meta.data(),
                                                meta.size());
                };
                if (repeat) compare(decoder, slot, device, w, h, chroma, raw, meta, packet, unsigned(repeat));
                assert(prepare() == packet.size());
                // Neither the mapping nor its metadata remains live after the call.
                std::fill(raw.begin(), raw.end(), 0);
                std::fill(meta.begin(), meta.end(), 0xff);
                id<MTLTexture> actual = (__bridge_transfer id<MTLTexture>)ReadyPyrowaveDecodeFrame(
                    decoder, *slot, nullptr, packet.size(), nullptr, 0);
                id<MTLTexture> reference =
                    (__bridge_transfer id<MTLTexture>)ReadyPyrowaveDecoderDecode(decoder, packet.data(), packet.size());
                const Bytes expected = pixels(queue, reference, w, h);
                assert(pixels(queue, actual, w, h) == expected);
                assert(*std::min_element(expected.begin(), expected.end()) !=
                       *std::max_element(expected.begin(), expected.end()));
                tested += expected.size();
                assert(!prepare());
                assert(!ReadyPyrowaveDecodeFrame(decoder, *slot, nullptr, packet.size(), nullptr, 0));
                std::fprintf(stderr, "PASS %ux%u %u %zu\n", w, h, chroma, packet.size());
            }
        for (auto *slot : slots)
            ReadyPyrowaveRelease(slot);
        ReadyPyrowaveDecoderDestroy(decoder);
        std::fprintf(stderr, "PASS Metal %d frames %zu BGRA bytes\n", argc - 1, tested);
    }
}
