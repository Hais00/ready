// SPDX-License-Identifier: GPL-3.0-only
// Offscreen. No game, driver discovery, window, presentation or store session.
// Every way a kernel or a draw reaches a descriptor, each result checked, then the cost of textures
// by ID against slices of one array. With --apple the same code runs on the local Metal device, which
// leaves what Metal leaves undefined (a slot with nothing bound, a read past the end) unchecked.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"

static id<MTLDevice> device;
static id<MTLLibrary> library;
static BOOL external;
static const char *scenario = "setup";

__attribute__((noreturn, format(printf, 1, 2))) static void die(const char *format, ...) {
    va_list args;
    va_start(args, format);
    fprintf(stderr, "FAIL scenario=%s: ", scenario);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    fflush(NULL);
    _exit(1);
}
#define need(ok, what) do { if (!(ok)) die("could not %s", what); } while (0)

static id<MTLComputePipelineState> kernel(NSString *name) {
    NSError *error = nil;
    id<MTLFunction> f = [library newFunctionWithName:name];
    need(f, name.UTF8String);
    id<MTLComputePipelineState> p = [device newComputePipelineStateWithFunction:f error:&error];
    if (!p) die("pipeline %s: %s", name.UTF8String, error.localizedDescription.UTF8String);
    return p;
}
static id<MTLRenderPipelineState> render(NSString *vertex, NSString *fragment) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [library newFunctionWithName:vertex];
    d.fragmentFunction = [library newFunctionWithName:fragment];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    NSError *error = nil;
    id<MTLRenderPipelineState> p = [device newRenderPipelineStateWithDescriptor:d error:&error];
    if (!p) die("pipeline %s: %s", fragment.UTF8String, error.localizedDescription.UTF8String);
    return p;
}
static id<MTLBuffer> buffer(NSUInteger length) {
    id<MTLBuffer> b = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
    need(b && b.contents, "make a buffer");
    memset(b.contents, 0, length);
    return b;
}
static id<MTLTexture> texture(NSUInteger width, MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                width:width height:1 mipmapped:NO];
    d.usage = usage;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [device newTextureWithDescriptor:d];
    need(t, "make a texture");
    return t;
}
// The one pixel of the texture numbered n.
static uint32_t colour(uint32_t n) { return (n & 255) | ((n >> 8) & 255) << 8 | ((n * 7) & 255) << 16 | 0xff000000u; }
static id<MTLTexture> coloured(uint32_t n) {
    id<MTLTexture> t = texture(1, MTLTextureUsageShaderRead);
    const uint32_t c = colour(n);
    [t replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&c bytesPerRow:4];
    return t;
}
static void line(id<MTLComputeCommandEncoder> e, NSUInteger width) {
    [e dispatchThreads:MTLSizeMake(width, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
}
static void finish(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) die("command buffer: %s", cb.error.localizedDescription.UTF8String);
}
static void checkColours(const uint32_t *got, uint32_t count, uint32_t first, const char *what) {
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t c = colour(first + i);
        for (unsigned k = 0; k < 4; ++k)
            if (got[i * 4 + k] != ((c >> (8 * k)) & 255))
                die("%s: texture %u channel %u: expected %u, found %u", what, first + i, k, (c >> (8 * k)) & 255, got[i * 4 + k]);
    }
}

// 2048 textures by ID, each read back as its own colour, by a kernel and by draws.
static void byID(id<MTLCommandQueue> queue) {
    scenario = "textures by ID";
    enum { Count = 2048 };
    static id<MTLTexture> all[Count];
    id<MTLBuffer> table = buffer(Count * sizeof(MTLResourceID)), out = buffer(Count * 16);
    for (uint32_t i = 0; i < Count; ++i) {
        all[i] = coloured(i);
        ((MTLResourceID *)table.contents)[i] = all[i].gpuResourceID;
    }
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [device newTextureWithDescriptor:d];
    id<MTLBuffer> pixels = buffer(64 * 64 * 4);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:kernel(@"read_ids")];
    [e setBuffer:table offset:0 atIndex:0];
    [e setBuffer:out offset:0 atIndex:1];
    for (uint32_t i = 0; i < Count; ++i) [e useResource:all[i] usage:MTLResourceUsageRead];
    line(e, Count);
    [e endEncoding];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
    [r setRenderPipelineState:render(@"cell_vertex", @"cell_ids")];
    [r setFragmentBuffer:table offset:0 atIndex:0];
    for (uint32_t i = 0; i < 64; ++i) [r useResource:all[i] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:64];
    [r endEncoding];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    [b copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 64, 1)
              toBuffer:pixels destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:64 * 256];
    [b endEncoding];
    finish(cb);
    checkColours(out.contents, Count, 0, "kernel");
    const uint32_t *p = pixels.contents;
    for (uint32_t y = 0; y < 64; ++y)
        for (uint32_t x = 0; x < 64; ++x)
            if (p[y * 64 + x] != colour(y / 8 * 8 + x / 8))
                die("draw: pixel %u,%u: expected %08x, found %08x", x, y, colour(y / 8 * 8 + x / 8), p[y * 64 + x]);
}

// A clear-only pass can share its successor's identical clear. A different clear must still run.
// The four indexed draws visit three offsets in one buffer, then return to the first.
static void clearsAndIndices(id<MTLCommandQueue> queue) {
    scenario = "private clears and indexed offsets";
    enum { Side = 64, Row = Side * 4 };
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                width:Side height:Side mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [device newTextureWithDescriptor:d];
    need(target, "make a private render target");
    id<MTLRenderPipelineState> pipeline = render(@"cell_vertex", @"cell_ids");
    const uint16_t data[] = {0, 1, 2, 3, 4, 5, 0, 1, 5};
    const NSUInteger offsets[] = {0, 3, 6, 0};
    id<MTLBuffer> indices = buffer(sizeof(data)), table = buffer(4 * sizeof(MTLResourceID));
    id<MTLBuffer> pixels = buffer(Side * Row);
    memcpy(indices.contents, data, sizeof(data));
    id<MTLTexture> colors[4];
    for (unsigned cell = 0; cell < 4; ++cell) {
        colors[cell] = coloured(cell + 1);
        ((MTLResourceID *)table.contents)[cell] = colors[cell].gpuResourceID;
    }
    for (unsigned different = 0; different < 2; ++different) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 1, 1);
        id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
        [r endEncoding];
        if (different) pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 1, 0, 1);
        r = [cb renderCommandEncoderWithDescriptor:pass];
        [r setRenderPipelineState:pipeline];
        [r setFragmentBuffer:table offset:0 atIndex:0];
        for (unsigned cell = 0; cell < 4; ++cell)
            [r useResource:colors[cell] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        for (unsigned cell = 0; cell < 4; ++cell)
            [r drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                         indexBuffer:indices indexBufferOffset:offsets[cell] * sizeof(data[0])
                       instanceCount:1 baseVertex:0 baseInstance:cell];
        [r endEncoding];
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(Side, Side, 1) toBuffer:pixels destinationOffset:0
               destinationBytesPerRow:Row destinationBytesPerImage:Side * Row];
        [b endEncoding];
        finish(cb);
        const uint32_t *p = pixels.contents;
        const uint32_t clear = different ? 0xff00ffffu : 0xffff00ffu;
        for (unsigned y = 0; y < Side; ++y) {
            for (unsigned x = 0; x < Side; ++x) {
                uint32_t want = clear;
                if (y < 8 && x < 32) {
                    const unsigned cell = x / 8, xi = x % 8;
                    // Sample all interiors and background. Pixel centers exactly on a
                    // triangle edge are outside the assertion.
                    if (xi + y == 7 || xi == y) continue;
                    const BOOL covered = cell == 1 ? xi + y > 7 : cell == 2 ? xi > y : xi + y < 7;
                    if (covered) want = colour(cell + 1);
                }
                if (p[y * Side + x] != want)
                    die("%s clear: pixel %u,%u: expected %08x, found %08x",
                        different ? "different" : "identical", x, y, want, p[y * Side + x]);
            }
        }
    }
}

// Textures released once their command buffer is committed and others made while it is in flight:
// each must still read its own, and the next rounds, at indices given back, the new ones.
static void reuse(id<MTLCommandQueue> queue) {
    scenario = "indices reused";
    enum { Rounds = 12, InFlight = 6, Count = 96 };
    id<MTLComputePipelineState> read = kernel(@"read_ids");
    id<MTLSharedEvent> gate = [device newSharedEvent];
    uint32_t made = 0;
    for (unsigned round = 0; round < Rounds; ++round) {
        id<MTLCommandBuffer> cbs[InFlight];
        id<MTLBuffer> outs[InFlight];
        uint32_t first[InFlight];
        for (unsigned f = 0; f < InFlight; ++f) @autoreleasepool {
            id<MTLBuffer> table = buffer(Count * sizeof(MTLResourceID));
            outs[f] = buffer(Count * 16);
            first[f] = made;
            cbs[f] = [queue commandBuffer];
            [cbs[f] encodeWaitForEvent:gate value:round + 1];
            id<MTLComputeCommandEncoder> e = [cbs[f] computeCommandEncoder];
            [e setComputePipelineState:read];
            [e setBuffer:table offset:0 atIndex:0];
            [e setBuffer:outs[f] offset:0 atIndex:1];
            for (uint32_t i = 0; i < Count; ++i, ++made) {
                id<MTLTexture> t = coloured(made);
                ((MTLResourceID *)table.contents)[i] = t.gpuResourceID;
                [e useResource:t usage:MTLResourceUsageRead];
            }
            line(e, Count);
            [e endEncoding];
            [cbs[f] commit];
        }
        gate.signaledValue = round + 1;
        for (unsigned f = 0; f < InFlight; ++f) {
            [cbs[f] waitUntilCompleted];
            need(cbs[f].status == MTLCommandBufferStatusCompleted, "complete a frame");
            checkColours(outs[f].contents, Count, first[f], "frame");
        }
    }
}

// Nearest and linear, clamped and repeating, by ID and in slots.
static void samplers(id<MTLCommandQueue> queue) {
    scenario = "samplers";
    static const uint32_t want[8] = {0, 60, 0, 60, 200, 200, 0, 20};
    id<MTLSamplerState> s[4];
    for (unsigned i = 0; i < 4; ++i) {
        MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
        d.minFilter = d.magFilter = i & 1 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.sAddressMode = d.tAddressMode = i & 2 ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeClampToEdge;
        d.supportArgumentBuffers = YES;
        s[i] = [device newSamplerStateWithDescriptor:d];
        need(s[i], "make a sampler");
    }
    id<MTLTexture> t = texture(2, MTLTextureUsageShaderRead);
    const uint32_t texels[2] = {0xff000000u, 0xff0000c8u};
    [t replaceRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0 withBytes:texels bytesPerRow:8];
    id<MTLBuffer> table = buffer(5 * 8), byId = buffer(32), slots = buffer(32);
    for (unsigned i = 0; i < 4; ++i) ((MTLResourceID *)table.contents)[i] = s[i].gpuResourceID;
    ((MTLResourceID *)table.contents)[4] = t.gpuResourceID;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:kernel(@"sample_ids")];
    [e setBuffer:table offset:0 atIndex:0];
    [e setBuffer:byId offset:0 atIndex:1];
    [e useResource:t usage:MTLResourceUsageRead];
    line(e, 8);
    [e setComputePipelineState:kernel(@"sample_slots")];
    [e setTexture:t atIndex:0];
    for (unsigned i = 0; i < 4; ++i) [e setSamplerState:s[i] atIndex:i];
    [e setBuffer:slots offset:0 atIndex:1];
    line(e, 8);
    [e endEncoding];
    finish(cb);
    for (unsigned i = 0; i < 8; ++i) {
        const uint32_t a = ((uint32_t *)byId.contents)[i], b = ((uint32_t *)slots.contents)[i];
        if (abs((int)a - (int)want[i]) > 2) die("by ID, sample %u: expected %u, found %u", i, want[i], a);
        if (abs((int)b - (int)want[i]) > 2) die("in slots, sample %u: expected %u, found %u", i, want[i], b);
    }
}

static uint32_t stored(uint32_t i, uint32_t salt) {
    return ((i + salt) & 255) | ((i * 3 + salt) & 255) << 8 | (salt & 255) << 16 | 0xff000000u;
}
static void storageTextures(id<MTLCommandQueue> queue) {
    scenario = "storage textures";
    enum { Count = 256 };
    static id<MTLTexture> byId[Count], slots[8];
    id<MTLBuffer> table = buffer(Count * 8);
    for (uint32_t i = 0; i < Count; ++i) {
        byId[i] = texture(1, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);
        ((MTLResourceID *)table.contents)[i] = byId[i].gpuResourceID;
    }
    for (uint32_t i = 0; i < 8; ++i) slots[i] = texture(1, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);
    for (uint32_t salt = 5; salt < 9; ++salt) {
        id<MTLBuffer> back = buffer((Count + 8) * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:kernel(@"write_ids")];
        [e setBuffer:table offset:0 atIndex:0];
        [e setBytes:&salt length:4 atIndex:1];
        for (uint32_t i = 0; i < Count; ++i) [e useResource:byId[i] usage:MTLResourceUsageWrite];
        line(e, Count);
        const uint32_t other = salt + 100;
        [e setComputePipelineState:kernel(@"write_slots")];
        for (uint32_t i = 0; i < 8; ++i) [e setTexture:slots[i] atIndex:i];
        [e setBytes:&other length:4 atIndex:1];
        line(e, 8);
        [e endEncoding];
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        for (uint32_t i = 0; i < Count + 8; ++i)
            [b copyFromTexture:i < Count ? byId[i] : slots[i - Count] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                    sourceSize:MTLSizeMake(1, 1, 1) toBuffer:back destinationOffset:i * 4 destinationBytesPerRow:4 destinationBytesPerImage:4];
        [b endEncoding];
        finish(cb);
        for (uint32_t i = 0; i < Count + 8; ++i) {
            const uint32_t got = ((uint32_t *)back.contents)[i], want = i < Count ? stored(i, salt) : stored(i - Count, other);
            if (got != want) die("texture %u: expected %08x, found %08x", i, want, got);
        }
    }
}

// Uniform and storage texel buffers by ID, each at its own place in two buffers.
static void texelBuffers(id<MTLCommandQueue> queue) {
    scenario = "texture buffers";
    enum { Count = 24, Width = 64, Step = 512 };
    id<MTLBuffer> from = buffer(Count * Step), to = buffer(Count * Step), table = buffer(Count * 16), out = buffer(Count * Width * 4);
    static id<MTLTexture> views[2 * Count];
    for (uint32_t k = 0; k < Count; ++k) {
        for (uint32_t x = 0; x < Width; ++x) ((uint32_t *)from.contents)[k * Step / 4 + x] = (k + 1) << 24 | x;
        for (unsigned w = 0; w < 2; ++w) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                width:Width resourceOptions:MTLResourceStorageModeShared usage:w ? MTLTextureUsageShaderWrite : MTLTextureUsageShaderRead];
            views[2 * k + w] = [(w ? to : from) newTextureWithDescriptor:d offset:k * Step bytesPerRow:Width * 4];
            need(views[2 * k + w], "make a texture buffer");
            ((MTLResourceID *)table.contents)[2 * k + w] = views[2 * k + w].gpuResourceID;
        }
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:kernel(@"texel_ids")];
    [e setBuffer:table offset:0 atIndex:0];
    [e setBuffer:out offset:0 atIndex:1];
    for (uint32_t k = 0; k < Count; ++k) {
        [e useResource:views[2 * k] usage:MTLResourceUsageRead];
        [e useResource:views[2 * k + 1] usage:MTLResourceUsageWrite];
    }
    [e dispatchThreads:MTLSizeMake(Width, Count, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [e endEncoding];
    finish(cb);
    for (uint32_t k = 0; k < Count; ++k)
        for (uint32_t x = 0; x < Width; ++x) {
            const uint32_t want = (k + 1) << 24 | x, read = ((uint32_t *)out.contents)[k * Width + x],
                           wrote = ((uint32_t *)to.contents)[k * Step / 4 + x];
            if (read != want) die("read %u of view %u: expected %08x, found %08x", x, k, want, read);
            if (wrote != (want ^ 0x5a5a5a5au)) die("write %u of view %u: expected %08x, found %08x", x, k, want ^ 0x5a5a5a5au, wrote);
        }
}

// What a slot holds, as the test set it.
typedef struct { int kind; uint32_t buffer, offset, tag; } Slot; // kind: 0 nothing, 1 buffer, 2 bytes
enum { Pool = 8, Words = 4096, Bytes = 64 };
static uint32_t random32(uint64_t *state) {
    *state = *state * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(*state >> 32);
}
// Kernels of 1, 7, 16 and 31 buffers over bound buffers, offsets, setBytes, empty slots and reads
// past the end, only some slots changed from one dispatch to the next, with textures by ID between.
static void boundBuffers(id<MTLCommandQueue> queue, uint64_t seed, unsigned dispatches) {
    static const unsigned counts[4] = {1, 7, 16, 31};
    id<MTLComputePipelineState> kernels[4] = {kernel(@"bound1"), kernel(@"bound7"), kernel(@"bound16"), kernel(@"bound31")};
    id<MTLComputePipelineState> mixed = kernel(@"mixed");
    id<MTLBuffer> pool[Pool], out = buffer(dispatches * 256), table = buffer(64 * 8),
        sums = buffer(dispatches * 256);
    for (unsigned p = 0; p < Pool; ++p) {
        pool[p] = buffer(Words * 4);
        for (uint32_t w = 0; w < Words; ++w) ((uint32_t *)pool[p].contents)[w] = (p + 1) << 24 | w;
    }
    id<MTLTexture> textures[64];
    for (uint32_t i = 0; i < 64; ++i) {
        textures[i] = coloured((uint32_t)seed * 64 + i);
        ((MTLResourceID *)table.contents)[i] = textures[i].gpuResourceID;
    }
    uint32_t *want = calloc(dispatches, 31 * 4);
    uint8_t *past = calloc(dispatches, 31);
    Slot slots[31] = {0};
    uint64_t state = seed * 0x9e3779b97f4a7c15ull + 1;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    BOOL fresh = YES;
    NSMutableArray<id<MTLCommandBuffer>> *all = [NSMutableArray array];
    for (unsigned d = 0; d < dispatches; ++d) {
        if (d && d % 700 == 0) {
            [e endEncoding];
            [cb commit];
            [all addObject:cb];
            cb = [queue commandBuffer];
            e = [cb computeCommandEncoder];
            fresh = YES;
        } else if (d && d % 90 == 0) {
            [e endEncoding];
            e = [cb computeCommandEncoder];
            fresh = YES;
        }
        const unsigned which = (d / 7) % 4, n = counts[which];
        [e setComputePipelineState:kernels[which]];
        uint32_t index = random32(&state) % (Bytes / 4);
        const BOOL beyond = external && d % 11 == 5;
        if (beyond) index = 1u << 20;
        for (unsigned s = 1; s < 31; ++s) {
            const uint32_t roll = random32(&state) % 16;
            if (!fresh && roll > 2) continue;
            Slot *slot = &slots[s];
            if (!fresh && roll == 2 && slot->kind == 1) {
                slot->offset = (random32(&state) % 64) * 16;
                [e setBufferOffset:slot->offset atIndex:s];
                continue;
            }
            const uint32_t kind = random32(&state) % 8;
            if (kind == 0 && external) {
                *slot = (Slot){0};
                [e setBuffer:nil offset:0 atIndex:s];
            } else if (kind <= 1) {
                uint32_t bytes[Bytes / 4];
                const uint32_t tag = 0xee000000u | s << 16 | (d & 0xffff);
                for (unsigned w = 0; w < Bytes / 4; ++w) bytes[w] = tag + (w << 8);
                *slot = (Slot){2, 0, 0, tag};
                [e setBytes:bytes length:sizeof bytes atIndex:s];
            } else {
                *slot = (Slot){1, random32(&state) % Pool, (random32(&state) % 64) * 16, 0};
                [e setBuffer:pool[slot->buffer] offset:slot->offset atIndex:s];
            }
        }
        // Now and then bytes long enough that the ring goes on in another block.
        if (d % 23 == 0) {
            static __thread uint32_t large[1024];
            for (unsigned w = 0; w < 1024; ++w) large[w] = 0xdd000000u | (d << 10) | w;
            slots[30] = (Slot){2, 0, 0, large[0]};
            [e setBytes:large length:sizeof large atIndex:30];
        }
        fresh = NO;
        uint32_t *o = (uint32_t *)out.contents + d * 64;
        o[63] = n == 1 ? d : index;
        want[d * 31] = n == 1 ? d * 3 + 1 : n;
        for (unsigned s = 1; s < n; ++s) {
            const Slot *slot = &slots[s];
            const BOOL large = slot->kind == 2 && (slot->tag >> 24) == 0xdd;
            uint32_t value = 0;
            if (slot->kind == 1 && !beyond) value = (slot->buffer + 1) << 24 | (slot->offset / 4 + index);
            if (slot->kind == 2 && !beyond) value = large ? slot->tag + index : slot->tag + (index << 8);
            want[d * 31 + s] = value;
            past[d * 31 + s] = beyond && slot->kind == 1 ? slot->buffer + 1 : 0;
        }
        [e setBuffer:out offset:d * 256 atIndex:0];
        line(e, 1);
        if (d % 13 == 4) {
            [e setComputePipelineState:mixed];
            [e setBuffer:sums offset:d * 256 atIndex:0];
            [e setBuffer:pool[d % Pool] offset:(d % 16) * 16 atIndex:1];
            [e setBuffer:table offset:0 atIndex:2];
            for (unsigned i = 0; i < 64; ++i) [e useResource:textures[i] usage:MTLResourceUsageRead];
            line(e, 64);
            // The slots the mixed kernel took are set again.
            slots[1] = (Slot){1, d % Pool, (d % 16) * 16, 0};
            slots[2] = (Slot){1, 0, 0, 0};
            [e setBuffer:pool[0] offset:0 atIndex:2];
        }
    }
    [e endEncoding];
    finish(cb);
    for (id<MTLCommandBuffer> c in all) {
        [c waitUntilCompleted];
        need(c.status == MTLCommandBufferStatusCompleted, "complete the dispatches");
    }
    for (unsigned d = 0; d < dispatches; ++d) {
        const uint32_t *o = (uint32_t *)out.contents + d * 64;
        const unsigned n = counts[(d / 7) % 4];
        for (unsigned s = 0; s < n; ++s) {
            // Past the end, Vulkan's robust access gives zero or a word of the same buffer.
            const BOOL own = past[d * 31 + s] && (o[s] >> 24) == past[d * 31 + s];
            if (o[s] != want[d * 31 + s] && !own)
                die("dispatch %u of %u buffers, slot %u: expected %08x, found %08x", d, n, s, want[d * 31 + s], o[s]);
        }
        if (d % 13 == 4)
            for (uint32_t i = 0; i < 64; ++i) {
                const uint32_t value = ((d % Pool + 1) << 24 | ((d % 16) * 4 + i)) + (colour((uint32_t)seed * 64 + i) & 255);
                const uint32_t got = ((uint32_t *)sums.contents)[d * 64 + i];
                if (got != value) die("dispatch %u, mixed %u: expected %08x, found %08x", d, i, value, got);
            }
    }
    free(want);
    free(past);
}

// Passes whose draws change the textures in slots, with a dispatch writing them between passes.
static void passes(id<MTLCommandQueue> queue) {
    scenario = "render passes";
    enum { Textures = 32 };
    static id<MTLTexture> t[Textures];
    for (uint32_t i = 0; i < Textures; ++i) t[i] = coloured(3000 + i);
    id<MTLRenderPipelineState> pipeline = render(@"cell_vertex", @"cell_slots");
    id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [device newTextureWithDescriptor:d];
    id<MTLComputePipelineState> write = kernel(@"time_write");
    id<MTLBuffer> counter = buffer(4);
    for (unsigned round = 0; round < 8; ++round) {
        id<MTLBuffer> pixels = buffer(64 * 64 * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        uint32_t want[64];
        for (unsigned part = 0; part < 4; ++part) {
            id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
            [c setComputePipelineState:write];
            [c setBuffer:counter offset:0 atIndex:0];
            line(c, 1);
            [c endEncoding];
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = part ? MTLLoadActionLoad : MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
            [r setRenderPipelineState:pipeline];
            [r setFragmentSamplerState:sampler atIndex:0];
            for (uint32_t i = 0; i < 8; ++i) [r setFragmentTexture:t[i] atIndex:i];
            uint32_t held[8] = {0, 1, 2, 3, 4, 5, 6, 7};
            for (uint32_t cell = part * 16; cell < part * 16 + 16; ++cell) {
                const uint32_t pick = (cell * 3 + round) % 8, at = (cell * 5 + round) % 8;
                if (cell % 3) {
                    held[at] = (cell + round * 11) % Textures;
                    [r setFragmentTexture:t[held[at]] atIndex:at];
                }
                want[cell] = colour(3000 + held[pick]);
                [r setFragmentBytes:&pick length:4 atIndex:0];
                [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:cell];
            }
            [r endEncoding];
        }
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 64, 1)
                  toBuffer:pixels destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:64 * 256];
        [b endEncoding];
        finish(cb);
        const uint32_t *p = pixels.contents;
        for (uint32_t cell = 0; cell < 64; ++cell) {
            const uint32_t got = p[(cell / 8 * 8 + 4) * 64 + cell % 8 * 8 + 4];
            if (got != want[cell]) die("round %u, cell %u: expected %08x, found %08x", round, cell, want[cell], got);
        }
    }
    if (*(uint32_t *)counter.contents != 32) die("dispatches between the passes: %u of 32", *(uint32_t *)counter.contents);
}

static double median(double *v, int n) {
    qsort_b(v, n, sizeof *v, ^int(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; });
    return v[n / 2];
}
// 2048 textures by ID against 2048 slices of one, with a barrier between groups of draws.
static void timing(id<MTLCommandQueue> queue) {
    scenario = "timing";
    enum { Draws = 6400, W = 1920, H = 1080, Runs = 12, Warm = 6, Textures = 2048 };
    id<MTLRenderPipelineState> p[2] = {render(@"time_vertex", @"time_ids"), render(@"time_vertex", @"time_array")};
    id<MTLComputePipelineState> w = kernel(@"time_write");
    MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
    x.storageMode = MTLStorageModePrivate;
    x.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [device newTextureWithDescriptor:x];
    x.width = x.height = 16;
    x.usage = MTLTextureUsageShaderRead;
    static id<MTLTexture> tex[Textures];
    // One after another in a heap: the texels of both kinds lie as close.
    MTLSizeAndAlign fit = [device heapTextureSizeAndAlignWithDescriptor:x];
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.storageMode = MTLStorageModePrivate;
    hd.size = (fit.size + fit.align) * Textures;
    id<MTLHeap> heap = [device newHeapWithDescriptor:hd];
    need(heap, "make a heap");
    for (int i = 0; i < Textures; ++i) need((tex[i] = [heap newTextureWithDescriptor:x]), "place a texture");
    x.textureType = MTLTextureType2DArray;
    x.arrayLength = Textures;
    id<MTLTexture> array = [device newTextureWithDescriptor:x];
    need(array, "make an array");
    const NSUInteger size = Draws * 256;
    id<MTLBuffer> shared = buffer(size), small = buffer(256),
                  priv = [device newBufferWithLength:size options:MTLResourceStorageModePrivate];
    for (int i = 0; i < Draws; ++i) {
        MTLResourceID *t = (MTLResourceID *)((uint8_t *)shared.contents + i * 256);
        uint32_t *s = (uint32_t *)((uint8_t *)shared.contents + i * 256 + 128);
        for (int k = 0; k < 8; ++k) {
            const int n = (i * 8 + k) * 5 % Textures;
            t[k] = tex[n].gpuResourceID;
            s[k] = (uint32_t)n;
        }
    }
    id<MTLCommandBuffer> up = [queue commandBuffer];
    id<MTLBlitCommandEncoder> n = [up blitCommandEncoder];
    [n copyFromBuffer:shared sourceOffset:0 toBuffer:priv destinationOffset:0 size:size];
    [n endEncoding];
    finish(up);
    printf("6400 draws of 16x16 pixels, 8 textures each, median GPU ms\n%-30s %12s %12s %12s\n",
           "groups with a barrier between", "2048 by ID", "2048 slices", "us a group");
    const int groups[] = {1, 20, 100, 200};
    for (int g = 0; g < 4; ++g) {
        double r[2];
        for (int test = 0; test < 2; ++test) {
            double v[Runs];
            for (int run = -Warm; run < Runs; ++run) @autoreleasepool {
                id<MTLCommandBuffer> b = [queue commandBuffer];
                const int count = groups[g];
                for (int k = 0; k < count; ++k) {
                    id<MTLComputeCommandEncoder> c = [b computeCommandEncoder];
                    [c setComputePipelineState:w];
                    [c setBuffer:small offset:0 atIndex:0];
                    line(c, 1);
                    [c endEncoding];
                    MTLRenderPassDescriptor *a = [MTLRenderPassDescriptor new];
                    a.colorAttachments[0].texture = target;
                    a.colorAttachments[0].loadAction = k ? MTLLoadActionLoad : MTLLoadActionClear;
                    a.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> e = [b renderCommandEncoderWithDescriptor:a];
                    [e setRenderPipelineState:p[test]];
                    if (!test) [e useHeap:heap];
                    else [e setFragmentTexture:array atIndex:0];
                    for (int j = k * Draws / count; j < (k + 1) * Draws / count; ++j) {
                        [e setFragmentBuffer:priv offset:(NSUInteger)j * 256 + (test ? 128 : 0) atIndex:0];
                        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:(NSUInteger)j];
                    }
                    [e endEncoding];
                }
                finish(b);
                if (run >= 0) v[run] = (b.GPUEndTime - b.GPUStartTime) * 1e3;
            }
            r[test] = median(v, Runs);
        }
        printf("%-30d %12.3f %12.3f %12.1f\n", groups[g], r[0], r[1], (r[0] - r[1]) * 1e3 / groups[g]);
        fflush(stdout);
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setbuf(stdout, NULL);
        external = argc == 2 && !strcmp(argv[1], "--require-ready");
        const BOOL apple = argc == 2 && !strcmp(argv[1], "--apple");
        if (!external && !apple) {
            fprintf(stderr, "usage: descriptors --require-ready | --apple\n");
            return 64;
        }
        if (external) {
            if (!getenv("READY_NATIVE_GPU_FD") && !getenv("READY_NATIVE_LOCAL")) return 64;
            need(RNMConnect(), "connect the renderer channel");
            device = RNMHostedDevice();
        } else
            device = MTLCreateSystemDefaultDevice();
        need(device && device.argumentBuffersSupport == MTLArgumentBuffersTier2, "get a tier 2 Metal device");
        NSString *dir = [@(argv[0]) stringByDeletingLastPathComponent];
        NSError *error = nil;
        library = [device newLibraryWithURL:[NSURL fileURLWithPath:[dir stringByAppendingPathComponent:@"Descriptors.metallib"]] error:&error];
        need(library, "load Descriptors.metallib");
        id<MTLCommandQueue> queue = [device newCommandQueue], second = [device newCommandQueue];
        need(queue && second, "make two queues");
#define RUN(call) do { call; printf("passed    %s\n", scenario); } while (0)
        RUN(clearsAndIndices(queue));
        RUN(byID(queue));
        RUN(reuse(queue));
        RUN(samplers(queue));
        RUN(storageTextures(queue));
        RUN(texelBuffers(queue));
        scenario = "bound buffers";
        RUN(boundBuffers(queue, 1, 2100));
        RUN(passes(queue));
        scenario = "two queues";
        dispatch_group_t group = dispatch_group_create();
        dispatch_queue_t work = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
        dispatch_group_async(group, work, ^{ @autoreleasepool { boundBuffers(queue, 2, 1400); } });
        dispatch_group_async(group, work, ^{ @autoreleasepool { boundBuffers(second, 3, 1400); } });
        dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
        printf("passed    %s\n", scenario);
        timing(queue);
        printf("descriptors: every check passed\n");
    }
    return 0;
}
