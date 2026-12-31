// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

// Only the verified direct hosted-game session provides this target. It
// owns either a surface ticket or a direct-display credit, never both.
@protocol RNMHostedDrawable <CAMetalDrawable>
// nil means the selected route accepted the frame. There is no on-glass timestamp.
- (NSString *)rnmPresentMode:(uint32_t)mode time:(CFTimeInterval)time gpuSeconds:(double)duration;
@optional
// A command buffer failed before a reserved ticket could be submitted.
// The host still owns the credit. Dropping it locally cannot complete it.
- (void)rnmPresentationFailed;
// Asynchronous PyroWave route, used instead of rnmPresentMode. Prepare checks
// and claims the drawable before the encode is posted: nil means accepted.
// Then exactly one of the two others, in present order, off the submission
// queue. The packet is borrowed until return.
- (NSString *)rnmPreparePacketPresentMode:(uint32_t)mode time:(CFTimeInterval)time;
- (void)rnmPresentPacket:(const void *)bytes length:(size_t)length mode:(uint32_t)mode time:(CFTimeInterval)time
              gpuSeconds:(double)duration posted:(uint64_t)postedNS arrived:(uint64_t)arrivedNS;
- (void)rnmPacketFailed:(NSString *)reason;
@end

__attribute__((visibility("hidden"))) id<MTLDevice> RNMHostedDevice(void);
// Bytes queued to twins so far (TWIN.md), for tests.
__attribute__((visibility("hidden"))) uint64_t RNMTwinBytes(void);
__attribute__((visibility("hidden"))) BOOL RNMReadDrawable(id<MTLTexture> texture, void *base, size_t pitch);
__attribute__((visibility("hidden"))) BOOL RNMDisplayDrawable(id<MTLTexture> texture);
__attribute__((visibility("hidden"))) BOOL RNMEncodeDrawable(id<MTLTexture> texture, const void **bytes, size_t *size);

// MTLFunctionConstantValues exposes setters and NSCopying but no reader.
// Only the admitted external Metal session mirrors those public setters.
__attribute__((visibility("hidden"))) void RNMRecordConstants(MTLFunctionConstantValues *values, const void *bytes,
                                                              MTLDataType type, NSRange indices);
__attribute__((visibility("hidden"))) void RNMRejectNamedConstants(MTLFunctionConstantValues *values);
__attribute__((visibility("hidden"))) void RNMResetConstants(MTLFunctionConstantValues *values);
__attribute__((visibility("hidden"))) void RNMCopyConstants(MTLFunctionConstantValues *source,
                                                            MTLFunctionConstantValues *destination);
