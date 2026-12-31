// SPDX-License-Identifier: GPL-3.0-only
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <sys/socket.h>
#include "Benchmark.h"

static BOOL completed(id<MTLCommandBuffer> buffer) {
  if (!buffer) return YES;
  [buffer waitUntilCompleted];
  if (buffer.status == MTLCommandBufferStatusCompleted) return YES;
  fprintf(stderr, "benchmark submission failed: %s\n", buffer.error.localizedDescription.UTF8String);
  return NO;
}

int runBenchmark(CAMetalLayer *layer, id<MTLCommandQueue> queue, NSString *folder, int height, BOOL screen) {
  if (!queue || (height != 720 && height != 1080)) return 16;
  id<MTLDevice> device = layer.device;
  NSURL *file = [NSURL fileURLWithPath:[folder stringByAppendingPathComponent:@"Benchmark.metallib"]];
  NSError *error = nil;
  id<MTLLibrary> library = [device newLibraryWithURL:file error:&error];
  if (!library) { fprintf(stderr, "benchmark library: %s\n", error.localizedDescription.UTF8String); return 17; }
  MTLRenderPipelineDescriptor *pipeline = [MTLRenderPipelineDescriptor new];
  pipeline.vertexFunction = [library newFunctionWithName:@"ready_bench_triangle"];
  pipeline.fragmentFunction = [library newFunctionWithName:@"ready_bench_pattern"];
  pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
  id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
  if (!state) { fprintf(stderr, "benchmark pipeline: %s\n", error.localizedDescription.UTF8String); return 18; }
  layer.drawableSize = CGSizeMake(height * 16 / 9, height);
  layer.displaySyncEnabled = NO;
  BenchTimes times[BenchTotal];
  // The Ready renderer invokes command-buffer completion only after a
  // successful native display request and its matching RHG acknowledgement.
  // Read a slot only after waiting on its completion group.
  static uint64_t accepted[2], firstAck, lastAck, ackCount;
  unsigned frame = 0;
  id<MTLCommandBuffer> pending[2] = {nil, nil};
  for (; screen || frame < BenchTotal; ++frame) @autoreleasepool {
    if (!screen) times[frame].request = benchNow();
    if (!completed(pending[frame % 2])) return 19;
    double elapsed = 0;
    if (screen && frame >= 2) {
      if (!accepted[frame % 2] || !firstAck || accepted[frame % 2] < firstAck) return 24;
      elapsed = (accepted[frame % 2] - firstAck) / 1.e9;
      if (elapsed >= 2.4) break;
    }
    id<CAMetalDrawable> draw = [layer nextDrawable];
    if (!draw || draw.texture.device != device) return 20;
    if (!screen) times[frame].draw = benchNow();
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = draw.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return 21;
    float uniforms[] = {(float)frame, (float)((frame * 13) % 32) / 32.f, 0, 0};
    if (screen) {
      // Slow continuous motion, no alternating backgrounds or abrupt
      // changes in brightness on the physical display.
      uniforms[0] = (float)(elapsed * 9.);
      uniforms[1] = (float)(.45 + .18 * sin(elapsed * 2.));
      unsigned slot = frame % 2;
      [commands addCompletedHandler:^(id<MTLCommandBuffer> finished) {
        if (finished.status != MTLCommandBufferStatusCompleted) return;
        accepted[slot] = lastAck = benchNow();
        if (!ackCount) firstAck = lastAck;
        ++ackCount;
      }];
    }
    [encoder setRenderPipelineState:state];
    [encoder setFragmentBytes:uniforms length:sizeof(uniforms) atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    [commands presentDrawable:draw];
    [commands commit];
    pending[frame % 2] = commands;
  }
  if (!completed(pending[0]) || !completed(pending[1])) return 22;
  if (screen) {
    if (ackCount != frame || !firstAck || lastAck <= firstAck) return 25;
    DisplayTiming result = {device.registryID, firstAck, lastAck, ackCount};
    return send(BenchFD, &result, sizeof result, 0) == sizeof result ? 0 : 26;
  }
  // Wait only for the final host acknowledgement. The renderer remains
  // pipelined during the run, with no sleeps or artificial frame pacing.
  uint8_t ack = 0;
  if (send(BenchFD, times, sizeof times, 0) != sizeof times ||
      recv(BenchFD, &ack, 1, 0) != 1 || ack != 1) return 23;
  return 0;
}
