// SPDX-License-Identifier: GPL-3.0-only
// Test only: public Apple Metal, no window, no launcher, no other GPUs.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

static void check(bool ok, const char *why, NSError *error = nil) {
    if (!ok) {
        fprintf(stderr, "%s: %s\n", why, error ? error.localizedDescription.UTF8String : "failed");
        exit(1);
    }
}
#ifdef EDGE
constexpr unsigned Offset = 2;
#else
constexpr unsigned Offset = 0;
#endif
enum {
    Side = 16,
    Pixels = 256,
    Layers = 3,
    Levels = 2,
    References = 9 + 2 * Offset,
    Planes = Layers * Levels * References,
    Samples = Pixels * Planes
};
struct Pipeline {
    id<MTLLibrary> lib;
    id<MTLComputePipelineState> compute;
    id<MTLRenderPipelineState> fragment;
    id<MTLBuffer> out;
    id<MTLTexture> frag;
};
static id<MTLRenderPipelineState> render(id<MTLDevice> device, id<MTLLibrary> lib, MTLPixelFormat f) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"full_triangle"];
    if (f == MTLPixelFormatR32Float) {
        d.fragmentFunction = [lib newFunctionWithName:@"implicit_compare"];
        d.colorAttachments[0].pixelFormat = f;
    } else {
        d.fragmentFunction = [lib newFunctionWithName:@"populate"];
        d.depthAttachmentPixelFormat = f;
        if (f == MTLPixelFormatDepth32Float_Stencil8)
            d.stencilAttachmentPixelFormat = f;
    }
    NSError *error = nil;
    id<MTLRenderPipelineState> p = [device newRenderPipelineStateWithDescriptor:d error:&error];
    check(p != nil, "render pipeline", error);
    return p;
}
static bool compare(unsigned fn, float ref, float z) {
    switch (fn) {
    case 0:
        return false;
    case 1:
        return ref < z;
    case 2:
        return ref == z;
    case 3:
        return ref <= z;
    case 4:
        return ref > z;
    case 5:
        return ref != z;
    case 6:
        return ref >= z;
    case 7:
        return true;
    default:
        abort();
    }
}
int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        check(device && [device.name hasPrefix:@"Apple"] && device.hasUnifiedMemory && !device.removable,
              "requires built-in Apple GPU");
        fprintf(stderr, "Apple native only: %s\n", device.name.UTF8String);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        check(queue != nil, "queue");
        Pipeline p[2];
        for (unsigned i : {1u, 0u}) {
            NSURL *url = [NSURL fileURLWithPath:[NSString stringWithFormat:@"word%u.metallib", i]];
            NSError *err = nil;
            p[i].lib = [device newLibraryWithURL:url error:&err];
            check(p[i].lib != nil, "library", err);
            id<MTLFunction> kernel = [p[i].lib newFunctionWithName:@"probe"];
            check(kernel != nil, "kernel");
            p[i].compute = [device newComputePipelineStateWithFunction:kernel error:&err];
            check(p[i].compute != nil, "compute pipeline", err);
            p[i].fragment = render(device, p[i].lib, MTLPixelFormatR32Float);
            p[i].out = [device newBufferWithLength:Samples * sizeof(float)
                                           options:MTLResourceStorageModeShared];
            MTLTextureDescriptor *target =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                                                   width:Side
                                                                  height:Side
                                                               mipmapped:NO];
            target.usage = MTLTextureUsageRenderTarget;
            target.storageMode = MTLStorageModeShared;
            p[i].frag = [device newTextureWithDescriptor:target];
            check(p[i].out && p[i].frag, "readback staging");
            fprintf(stderr, "word %u: pipelines created\n", i);
        }
        unsigned errors = 0, total = 0, totalReference = 0, combined = 0;
        for (auto format :
             {MTLPixelFormatDepth32Float, MTLPixelFormatDepth16Unorm, MTLPixelFormatDepth32Float_Stencil8})
            @autoreleasepool {
                MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                                width:Side
                                                                                               height:Side
                                                                                            mipmapped:YES];
                desc.textureType = MTLTextureType2DArray;
                desc.arrayLength = Layers;
                desc.mipmapLevelCount = Levels;
                desc.storageMode = MTLStorageModePrivate;
                desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                id<MTLTexture> depth = [device newTextureWithDescriptor:desc];
                check(depth != nil, "test depth array");
                id<MTLRenderPipelineState> fill = render(device, p[1].lib, format);
                MTLDepthStencilDescriptor *state = [MTLDepthStencilDescriptor new];
                state.depthCompareFunction = MTLCompareFunctionAlways;
                state.depthWriteEnabled = YES;
                id<MTLDepthStencilState> ds = [device newDepthStencilStateWithDescriptor:state];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                for (unsigned l = 0; l < Layers; ++l)
                    for (unsigned m = 0; m < Levels; ++m) {
                        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                        pass.depthAttachment.texture = depth;
                        pass.depthAttachment.level = m;
                        pass.depthAttachment.slice = l;
                        pass.depthAttachment.loadAction = MTLLoadActionClear;
                        pass.depthAttachment.storeAction = MTLStoreActionStore;
                        if (format == MTLPixelFormatDepth32Float_Stencil8) {
                            pass.stencilAttachment.texture = depth;
                            pass.stencilAttachment.level = m;
                            pass.stencilAttachment.slice = l;
                            pass.stencilAttachment.loadAction = MTLLoadActionClear;
                            pass.stencilAttachment.storeAction = MTLStoreActionStore;
                        }
                        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
                        uint32_t shift = l * 5 + m * 7;
                        [e setRenderPipelineState:fill];
                        [e setDepthStencilState:ds];
                        [e setFragmentBytes:&shift length:4 atIndex:0];
                        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                        [e endEncoding];
                    }
                [cb commit];
                [cb waitUntilCompleted];
                check(cb.status == MTLCommandBufferStatusCompleted, "depth pass", cb.error);
                for (unsigned linear = 0; linear < 2; ++linear)
                    for (unsigned mode = 0; mode < 8; ++mode)
                        @autoreleasepool {
                            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                            sd.minFilter = sd.magFilter =
                                linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
                            sd.mipFilter = MTLSamplerMipFilterNearest;
                            sd.compareFunction = (MTLCompareFunction)mode;
                            sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
                            id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:sd];
                            check(sampler != nil, "sampler");
                            cb = [queue commandBuffer];
                            for (unsigned i = 0; i < 2; ++i) {
                                id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                                [e setComputePipelineState:p[i].compute];
                                [e setTexture:depth atIndex:0];
                                [e setSamplerState:sampler atIndex:0];
                                [e setBuffer:p[i].out offset:0 atIndex:0];
                                [e dispatchThreadgroups:MTLSizeMake(2, 2, Planes)
                                    threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                                [e endEncoding];
                                MTLRenderPassDescriptor *pass =
                                    [MTLRenderPassDescriptor renderPassDescriptor];
                                pass.colorAttachments[0].texture = p[i].frag;
                                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                                id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
                                [r setRenderPipelineState:p[i].fragment];
                                [r setFragmentTexture:depth atIndex:0];
                                [r setFragmentSamplerState:sampler atIndex:0];
                                [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                                [r endEncoding];
                            }
                            [cb commit];
                            [cb waitUntilCompleted];
                            check(cb.status == MTLCommandBufferStatusCompleted, "compare", cb.error);
                            float raster[2][Pixels];
                            for (unsigned i = 0; i < 2; ++i)
                                [p[i].frag getBytes:raster[i]
                                        bytesPerRow:Side * 4
                                         fromRegion:MTLRegionMake2D(0, 0, Side, Side)
                                        mipmapLevel:0];
                            float *a = (float *)p[0].out.contents, *b = (float *)p[1].out.contents;
                            unsigned bad = 0, rbad = 0, reference = 0, mixed = 0;
                            for (unsigned j = 0; j < Samples; ++j) {
                                if (a[j] != b[j] || !std::isfinite(a[j]))
                                    ++bad;
                                unsigned plane = j / Pixels, m = plane % 2, l = (plane / 2) % Layers;
                                unsigned x = (j % Side) >> m, y = ((j / Side) % Side) >> m;
                                if (format == MTLPixelFormatDepth32Float && !linear) {
                                    const float z = float((x + 3 * y + 5 * l + 7 * m) % 16) / 16;
                                    if (b[j] != compare(mode, float(int(plane / 6) - int(Offset)) / 8, z))
                                        ++reference;
                                    ++totalReference;
                                }
                            }
                            for (unsigned j = 0; j < Pixels; ++j) {
                                if (raster[0][j] != raster[1][j] || !std::isfinite(raster[0][j]))
                                    ++rbad;
                                if (raster[1][j] > 0 && raster[1][j] < 1)
                                    ++mixed;
                            }
                            printf("format=%lu linear=%u compare=%u kernelDiff=%u fragmentDiff=%u refDiff=%u "
                                   "mixed=%u\n",
                                   (unsigned long)format, linear, mode, bad, rbad, reference, mixed);
                            fflush(stdout);
                            total += Samples + Pixels;
                            errors += bad + rbad + reference;
                            combined += mixed;
                        }
            }
        printf("pairs=%u CPUReference=%u differingOrInvalid=%u mixed=%u\n", total, totalReference, errors,
               combined);
        return errors || (!Offset && !combined);
    }
}
