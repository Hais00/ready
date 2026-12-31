/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

#import <Foundation/Foundation.h>
#import <ReadyHostedView.h>

NS_ASSUME_NONNULL_BEGIN

// Dictionary keys are an explicit provider contract; missing or unknown keys
// fail closed. `mode` is `physicalExternalGPU` or an explicit
// `explicitCpuDiagnostic` configuration; the latter never makes output-ready true.
@interface ReadyIOSurfaceUploadClient : NSObject

- (nullable instancetype)initWithConfiguration:(NSDictionary<NSString *, id> *)configuration
                                          error:(NSError * _Nullable * _Nullable)error;

// Registers the callback and its private context with the real attempt09 host
// API. The wrapper keeps the context private; callers never pass it over IPC.
- (BOOL)attachToWineHost:(RHGHostRef)host NS_SWIFT_NAME(attach(toWineHost:));
@property(nonatomic, readonly) BOOL physicalOutputProven;
/// False for a retained failed-start owner that is still reaping its child.
@property(nonatomic, readonly) BOOL readyForFrameHandoff;

- (BOOL)waitForFirstOwnedCopyWithTimeoutMilliseconds:(uint32_t)timeoutMilliseconds
    NS_SWIFT_NAME(waitForFirstOwnedCopy(timeoutMilliseconds:));
- (BOOL)stopAndDestroyAfterHostCallbacksStoppedWithTimeoutMilliseconds:(uint32_t)timeoutMilliseconds
    NS_SWIFT_NAME(stopAndDestroyAfterHostCallbacksStopped(timeoutMilliseconds:));
- (NSDictionary<NSString *, NSNumber *> *)statistics;
- (BOOL)stopAndDrainWithTimeoutMilliseconds:(uint32_t)timeoutMilliseconds
                                      error:(NSError * _Nullable * _Nullable)error;
- (BOOL)destroyAfterHostCallbacksStopped:(NSError * _Nullable * _Nullable)error;

@end

NS_ASSUME_NONNULL_END
