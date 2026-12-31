// SPDX-License-Identifier: GPL-3.0-only
#import <Foundation/Foundation.h>

// Private WSD endpoint, owned and called serially by one display peer.
// A negative Linux errno goes into WSD_EV_ERROR before the next PONG.
enum {
    audioOpen = 20, audioStart = 21, audioStop = 22, audioReset = 23,
    audioClose = 24, audioOpenInput = 34,
};

// One mapping per hosted game. The last peer disposes its output units
// before releasing the clock, even after AppKit has retired the view.
@interface ReadyLinuxAudioClock : NSObject
- (instancetype)initWithTelemetryPath:(NSString *)path;
@end

@interface ReadyLinuxAudio : NSObject
- (instancetype)initWithClock:(ReadyLinuxAudioClock *)clock;
@property(nonatomic, assign) _Atomic uint64_t *silentFrames;
- (int32_t)request:(uint32_t)type data:(const void *)bytes length:(size_t)length fd:(int)fd;
@end
