// SPDX-License-Identifier: GPL-3.0-only
// A title with a window: it presents through CAMetalLayer from its own render thread for some seconds.
// Every frame carries its number (Picture.h), and the number is read back from the drawable itself.
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <stdatomic.h>
#include <stdlib.h>
#include "Picture.h"
#include "Title.h"

enum { InFlight = 3, Pitch = PictureWidth * 4 };
static _Atomic unsigned verified, wrong, failed;

static unsigned readNumber(const uint8_t *line, BOOL inverted) {
    unsigned number = 0;
    for (unsigned bit = 0; bit < PictureBits; ++bit)
        number |= (unsigned)((line[(bit * PictureBlock + PictureBlock / 2) * 4 + 1] > 127) != inverted) << bit;
    return number;
}

static int draw(CAMetalLayer *layer, double seconds, BOOL abrupt) {
    id<MTLDevice> device = layer.device;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    NSURL *file = [NSBundle.mainBundle URLForResource:@"Window" withExtension:@"metallib"];
    NSError *error = nil;
    id<MTLLibrary> library = file ? [device newLibraryWithURL:file error:&error] : nil;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [library newFunctionWithName:@"title_vertex"];
    d.fragmentFunction = [library newFunctionWithName:@"title_fragment"];
    d.colorAttachments[0].pixelFormat = layer.pixelFormat;
    id<MTLRenderPipelineState> pipeline = library ? [device newRenderPipelineStateWithDescriptor:d error:&error] : nil;
    id<MTLBuffer> lines = [device newBufferWithLength:2 * Pitch * InFlight options:MTLResourceStorageModeShared];
    if (!queue || !pipeline || !lines) {
        fprintf(stderr, "window: could not set up: %s\n", error.localizedDescription.UTF8String ?: "no error");
        return 2;
    }
    dispatch_semaphore_t room = dispatch_semaphore_create(InFlight);
    const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), length = (uint64_t)(seconds * 1e9);
    uint32_t frame = 0;
    for (; clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began < length; ++frame) @autoreleasepool {
        if (dispatch_semaphore_wait(room, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC))) {
            fprintf(stderr, "window: frame %u did not complete in 20 s\n", frame);
            return 3;
        }
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        if (!drawable) {
            fprintf(stderr, "window: no drawable for frame %u\n", frame);
            return 4;
        }
        const NSUInteger place = (frame % InFlight) * 2 * Pitch;
        const uint32_t number = frame & ((1u << PictureBits) - 1);
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
        [render setRenderPipelineState:pipeline];
        [render setFragmentBytes:&number length:sizeof number atIndex:0];
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [render endEncoding];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        for (unsigned row = 0; row < 2; ++row)
            [blit copyFromTexture:drawable.texture sourceSlice:0 sourceLevel:0
                     sourceOrigin:MTLOriginMake(0, row * PictureBlock + PictureBlock / 2, 0)
                       sourceSize:MTLSizeMake(PictureWidth, 1, 1) toBuffer:lines destinationOffset:place + row * Pitch
           destinationBytesPerRow:Pitch destinationBytesPerImage:Pitch];
        [blit endEncoding];
        [commands presentDrawable:drawable];
        [commands addCompletedHandler:^(id<MTLCommandBuffer> done) {
            const uint8_t *line = (const uint8_t *)lines.contents + place;
            if (done.status != MTLCommandBufferStatusCompleted) atomic_fetch_add(&failed, 1);
            else if (readNumber(line, NO) == number && readNumber(line + Pitch, YES) == number) atomic_fetch_add(&verified, 1);
            else atomic_fetch_add(&wrong, 1);
            dispatch_semaphore_signal(room);
        }];
        [commands commit];
    }
    // Some titles leave without closing anything, with work still on its way.
    if (abrupt) {
        printf("window    frames=%u abrupt end\n", frame);
        titleEnded("window", 0);
        _exit(0);
    }
    for (unsigned i = 0; i < InFlight; ++i)
        if (dispatch_semaphore_wait(room, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC))) return 3;
    for (unsigned i = 0; i < InFlight; ++i) dispatch_semaphore_signal(room);
    const double spent = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1e9;
    printf("window    frames=%u verified=%u wrong=%u failed=%u seconds=%.2f fps=%.1f\n", frame, atomic_load(&verified),
           atomic_load(&wrong), atomic_load(&failed), spent, frame / spent);
    return frame && atomic_load(&verified) == frame ? 0 : 1;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        double seconds = 4;
        BOOL abrupt = NO;
        for (int i = 1; i < argc; ++i) {
            if (!strcmp(argv[i], "--abrupt")) abrupt = YES;
            else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atof(argv[++i]);
            else return 64;
        }
        if (!(seconds > 0 && seconds <= 120)) return 64;
        titleStarted("window");
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(80, 80, PictureWidth / 2, PictureHeight / 2)
                                                       styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
        window.title = @"Ready title probe";
        window.releasedWhenClosed = NO;
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = MTLCreateSystemDefaultDevice();
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;
        layer.drawableSize = CGSizeMake(PictureWidth, PictureHeight);
        NSView *view = window.contentView;
        view.layer = layer;
        view.wantsLayer = YES;
        [window orderFront:nil];
        [NSThread detachNewThreadWithBlock:^{
            const int status = draw(layer, seconds, abrupt);
            dispatch_async(dispatch_get_main_queue(), ^{ exit(titleEnded("window", status)); });
        }];
        [NSApp run];
    }
    return 0;
}
