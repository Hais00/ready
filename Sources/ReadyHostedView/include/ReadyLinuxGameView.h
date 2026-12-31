/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef READY_LINUX_GAME_VIEW_H
#define READY_LINUX_GAME_VIEW_H

#ifdef __OBJC__
#import <AppKit/AppKit.h>

NS_ASSUME_NONNULL_BEGIN

/// Process-wide owners of the detached Mac pointer (CGAssociateMouseAndMouseCursorPosition).
/// The pointer stays detached while any owner holds it. Main thread only; each successful
/// detach is balanced by one attach.
FOUNDATION_EXPORT BOOL ReadyMousePointerDetach(void);
FOUNDATION_EXPORT void ReadyMousePointerAttach(void);

/// A session-scoped Voile display endpoint inside Ready's existing window.
/// Create and stop it on AppKit's main thread. The caller owns the socket directory.
@interface ReadyLinuxGameView : NSView
- (nullable instancetype)initWithFrame:(NSRect)frame
                       socketDirectory:(NSString *)directory
                         guestHostPath:(NSString *)guestHost
                                 error:(NSError **)error;
@property(nonatomic, copy, nullable) void (^firstFrame)(void);
/// A GPU-complete frame may unblock a visible virtual display even when
/// WindowServer gives no physical presentation timestamp. Not a shown frame.
@property(nonatomic, copy, nullable) void (^renderedFrameUnconfirmed)(void);
/// Session-scoped, timestamp-only callbacks. No guest memory or input data.
@property(atomic, copy, nullable) void (^frameAccepted)(uint64_t time);
@property(nonatomic, copy, nullable) void (^frameDisplayed)(uint64_t time);
/// Ignore Wine desktop repaints while waiting for the game's swapchain.
@property(atomic) BOOL requiresGameFrame;
/// When the resident Vulkan queue owns the swapchain, WSD carries only
/// window state and input. Acknowledge buffers without copying pixels.
@property(atomic) BOOL inputOnly;
/// Enable WSD display-link presentation only for a local Apple game.
- (BOOL)enableApplePresentation;
/// Ready for interaction; physical presentation is counted separately by telemetry.
@property(nonatomic, readonly) BOOL hasPresentedFrame;
@property(nonatomic, copy, nullable) void (^residentFrame)(CGImageRef image);
@property(nonatomic, getter=isOverlayVisible) BOOL overlayVisible;
/// Configure before launching the guest. Direct Display owns the pixels;
/// the WSD endpoint still owns the guest window's input and focus.
- (BOOL)configureResidentDisplayWidth:(uint32_t)width height:(uint32_t)height refreshHz:(uint32_t)refreshHz
    NS_SWIFT_NAME(configureResidentDisplay(width:height:refreshHz:));
/// Called before Wine launches. Only PyroWave titles bind a presentation
/// clock. A missing clock leaves PCM playback on the ordinary path.
- (void)prepareAudioClockWithTelemetryPath:(NSString *)path NS_SWIFT_NAME(prepareAudioClock(telemetryPath:));
- (void)residentDisplayDidPresent;
- (void)requestGuestClose;
- (void)stop;
@end

NS_ASSUME_NONNULL_END
#endif
#endif
