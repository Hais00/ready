// SPDX-License-Identifier: GPL-3.0-only
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include "Benchmark.h"

int runBenchmark(CAMetalLayer *layer, id<MTLCommandQueue> queue, NSString *folder, int height, BOOL screen);

static BOOL specialize(id<MTLLibrary> library, MTLFunctionConstantValues *values) {
  NSError *error = nil;
  id<MTLFunction> function = [library newFunctionWithName:@"ready_scene" constantValues:values error:&error];
  return !error && function && function.functionType == MTLFunctionTypeKernel;
}

// Exercise Metal's real class cluster, including the independent snapshot
// returned by copy. The wire peer checks every specialization and release.
static int checkSceneConstants(id<MTLDevice> device, NSString *folder) {
  @autoreleasepool {
    NSURL *file = [NSURL fileURLWithPath:[folder stringByAppendingPathComponent:@"Scene.metallib"]];
    id<MTLLibrary> library = [device newLibraryWithURL:file error:nil];
    if (!library) return 31;
    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    int32_t scene = 0;
    [values setConstantValue:&scene type:MTLDataTypeInt atIndex:0];
    if (!specialize(library, values)) return 32;
    MTLFunctionConstantValues *copy = [values copy];
    [values reset];
    if (!specialize(library, values)) return 33;
    scene = 1;
    [values setConstantValue:&scene type:MTLDataTypeInt atIndex:0];
    if (!specialize(library, values) || !specialize(library, copy)) return 34;
    return 0;
  }
}

int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc != 2 || !getenv("READY_HOSTED_GAME_SERVICE")) return 64;
    BOOL simulated = !strcmp(argv[1], "--mock-display");
    BOOL screen = !strcmp(argv[1], "--display");
    BOOL constants = !strcmp(argv[1], "--mock-constants");
    BOOL external = constants || screen || simulated || !strcmp(argv[1], "--pyrowave") || !strcmp(argv[1], "--external");
    [NSApplication sharedApplication];
    if (NSApp.activationPolicy != NSApplicationActivationPolicyAccessory) return 7;
    NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 320, 180)
      styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
    if (![NSStringFromClass([window class]) isEqual:@"RHGLogicalWindow"]) return 8;
    [window orderFront:nil];
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    BOOL usesReady = [NSStringFromClass([device class]) isEqual:@"RNVDevice"];
    if (!device || external != usesReady || (!external && ![device.name hasPrefix:@"Apple"])) return 9;
    NSArray<id<MTLDevice>> *devices=MTLCopyAllDevices();
    id<NSObject> observer=nil;
    NSArray<id<MTLDevice>> *observed=MTLCopyAllDevicesWithObserver(&observer,
        ^(id<MTLDevice> changed,MTLDeviceNotificationName name){(void)changed;(void)name;});
    if (observer) MTLRemoveDeviceObserver(observer);
    if (devices.count!=1 || observed.count!=1 || devices.firstObject.registryID!=device.registryID ||
        observed.firstObject.registryID!=device.registryID) return 19;
    if ((simulated || constants) && device.registryID != UINT64_MAX - 1) return 15;
    if (constants) return checkSceneConstants(device, [@(argv[0]) stringByDeletingLastPathComponent]);
    if (screen && (!getenv("READY_NATIVE_BENCH") || !benchDisplayRegistry() ||
                   device.registryID != benchDisplayRegistry())) {
      fprintf(stderr, "Display renderer does not match the admitted registry ID\n");
      return 15;
    }
    fprintf(stderr, "renderer=%s id=%llu guestWindow=logical activation=accessory\n",
            device.name.UTF8String, device.registryID);
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = device;
    layer.frame = CGRectMake(0, 0, 320, 180);
    layer.drawableSize = CGSizeMake(640, 360);
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = NO;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (getenv("READY_NATIVE_BENCH")) {
      return runBenchmark(layer, queue, [@(argv[0]) stringByDeletingLastPathComponent], atoi(getenv("READY_NATIVE_BENCH")), screen);
    }
    id<MTLBuffer> sample = simulated ? nil : [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    if (!queue || (!simulated && !sample)) return 10;
    for (unsigned frame = 0; frame < 42; ++frame) @autoreleasepool {
      id<CAMetalDrawable> draw = [layer nextDrawable];
      if (!draw || draw.texture.device != device) return 11;
      // Changing the expected RGBA color catches a repeated or stale frame.
      uint8_t expected[] = {32, 64, frame % 2 ? 192 : 128, 255};
      MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
      pass.colorAttachments[0].texture = draw.texture;
      pass.colorAttachments[0].loadAction = MTLLoadActionClear;
      pass.colorAttachments[0].storeAction = MTLStoreActionStore;
      pass.colorAttachments[0].clearColor = MTLClearColorMake(expected[2]/255., 64./255., 32./255., 1.);
      id<MTLCommandBuffer> commands = [queue commandBuffer];
      [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
      if (!simulated) {
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromTexture:draw.texture sourceSlice:0 sourceLevel:0
                 sourceOrigin:MTLOriginMake(320,180,0) sourceSize:MTLSizeMake(1,1,1)
                     toBuffer:sample destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:256];
        [blit endEncoding];
      }
      [commands presentDrawable:draw];
      [commands commit];
      [commands waitUntilCompleted];
      if (commands.status != MTLCommandBufferStatusCompleted) {
        fprintf(stderr, "frame=%u error=%s\n", frame, commands.error.localizedDescription.UTF8String);
        return 12;
      }
      if (!simulated) {
        const uint8_t *pixel = sample.contents;
        if (!pixel) return 13;
        if (frame < 2 || memcmp(pixel, expected, 4)) {
          fprintf(stderr, "frame=%u bgra=%u,%u,%u,%u expected=32,64,%u,255\n",
                  frame, pixel[0], pixel[1], pixel[2], pixel[3], expected[2]);
        }
        if (memcmp(pixel, expected, 4)) return 14;
      }
      [CATransaction flush];
      [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.017]];
    }
    [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.3]];
    fprintf(stderr, "completed=42 pixelsVerified=%d\n", simulated ? 0 : 42);
    return 0;
  }
}
