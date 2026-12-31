// SPDX-License-Identifier: GPL-3.0-only
#import "ReadyLinuxGameView.h"
#import "ReadyLinuxAudio.h"
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/QuartzCore.h>
#include <fcntl.h>
#include <libproc.h>
#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

// Published Voile WSD v1 wire layouts, from Zagrios and contributors.
// A buffer stays leased until the final GPU read or a fallback copy. This endpoint presents only inside
// its NSView and never creates an NSWindow or changes application identity.
// https://github.com/Zagrios/voile-lkd/blob/624ffd0c4408c4718d76d899db7d699e57d6386d/wsd/PROTOCOL.md
enum {
    hello = 1, createWindow = 2, destroyWindow = 3, showWindow = 4, fullscreen = 5,
    cursorVisible = 6, cursorClip = 7, relativeMouse = 8, attachBuffer = 9, detachBuffer = 10,
    presentBuffer = 11, setTitle = 12, setFrameRate = 13, ping = 14, setFrame = 17, presentRegion = 18,
    setStyle = 25, minimizeWindow = 26, appIcon = 27, cursorWarp = 29, cursorDefine = 30,
    cursorSet = 31, focusWindow = 32, screenSaver = 33, displayMode = 35,
    helloReply = 101, keyEvent = 102, buttonEvent = 103, motionEvent = 104, relativeEvent = 105, wheelEvent = 106,
    focusEvent = 107, resizeEvent = 108, closeEvent = 109, presentedEvent = 110, releaseEvent = 111,
    pong = 112, errorEvent = 113,
    maxPayload = 4096, maxDimension = 8192, maxWindows = 16, maxBuffers = 32, maxPeers = 16,
    noActivate = 1u << 6, frameSize = 1u << 1,
};

typedef struct { uint32_t type, length; } MessageHeader;
typedef struct { uint32_t id, value; } WindowFlag;
typedef struct { uint32_t id, width, height, style; } WindowCreate;
typedef struct { uint32_t id, flags; int32_t x, y; uint32_t width, height; } WindowFrame;
typedef struct { uint32_t id, width, height, stride, format, reserved; uint64_t offset, size; } BufferLayout;
typedef struct { uint32_t window, buffer; uint64_t serial, time; } Present;
typedef struct { Present present; int32_t x, y; uint32_t width, height; } Region;
typedef struct { uint32_t buffer, shown; uint64_t serial; } Release;
typedef struct {
    uint32_t window, buffer;
    uint64_t serial, clientTime, received, encoded, shown;
    uint32_t replaced, reserved;
} Presented;
typedef struct { uint32_t id, flags, key, modifiers; uint64_t time; } Key;
typedef struct { uint32_t id, button, down, modifiers; float x, y; uint64_t time; } Button;
typedef struct { uint32_t id, flags; float x, y; uint64_t time; } Motion;
// WSD_EV_RELATIVE: raw deltas while the guest asked for RELATIVE_MOUSE. wineobelisk.drv keeps the
// fractions of a pixel itself (relative_rest_x/y), so the host sends the exact float deltas.
typedef struct { uint32_t id, flags; float dx, dy; uint64_t time; } Relative;
// A key event carries up to 32 bytes of UTF-8 after it, built without an allocation.
typedef struct { Key key; char text[32]; } KeyMessage;
_Static_assert(sizeof(Key) == 24 && sizeof(Button) == 32 && sizeof(Motion) == 24 && sizeof(Relative) == 24 &&
               offsetof(KeyMessage, text) == sizeof(Key), "WSD v1 event layouts");

// NSEvent timestamps are seconds of the same clock as CLOCK_UPTIME_RAW (AppKit divides the
// CGEvent's nanosecond timestamp by 1e9; doubles keep nanoseconds exact for ~100 days of uptime).
// The time the user acted is what wineobelisk.drv compares with its last warp. Events without a
// believable time (synthetic ones carry 0) keep the time they are handled.
static uint64_t eventTime(NSEvent *event) {
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const NSTimeInterval seconds = event.timestamp;
    if (!(seconds > 0)) return now;
    const uint64_t time = (uint64_t)llround(seconds * 1e9);
    return time <= now && now - time < NSEC_PER_SEC ? time : now;
}

// The Mac pointer is one for the whole process: the display library's capture and a game's
// relative mouse share it, and it stays detached while either holds it.
static unsigned pointerDetachments;
BOOL ReadyMousePointerDetach(void) {
    if (!pointerDetachments && CGAssociateMouseAndMouseCursorPosition(false) != kCGErrorSuccess) return NO;
    ++pointerDetachments;
    return YES;
}
void ReadyMousePointerAttach(void) {
    if (pointerDetachments && !--pointerDetachments) CGAssociateMouseAndMouseCursorPosition(true);
}

@interface ReadyLinuxFrameBuffer : NSObject
@property(nonatomic) int fd;
@property(nonatomic) BufferLayout layout;
@property(nonatomic) void *mapping;
@property(nonatomic) size_t mappingLength;
@property(nonatomic, strong) id<MTLBuffer> storage;
@property(nonatomic, strong) id<MTLTexture> texture;
- (void)prepareTexture:(id<MTLDevice>)device;
- (nullable CGImageRef)copyFrame CF_RETURNS_RETAINED;
@end

@implementation ReadyLinuxFrameBuffer
- (void)dealloc {
    if (_mapping && !_storage) munmap(_mapping, _mappingLength);
    close(_fd);
}
- (void)prepareTexture:(id<MTLDevice>)device {
    if (!device || !_mapping || _storage) return;
    const MTLPixelFormat format = _layout.format == 1 ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm;
    const NSUInteger alignment = [device minimumLinearTextureAlignmentForPixelFormat:format];
    const size_t page = (size_t)getpagesize();
    const size_t offset = _layout.offset % page;
    if (!alignment || offset % alignment || _layout.stride % alignment) return;
    const size_t length = (_mappingLength + page - 1) & ~(page - 1);
    if (length > device.maxBufferLength) return;
    _storage = [device newBufferWithBytesNoCopy:_mapping length:length options:MTLResourceStorageModeShared
                                     deallocator:^(void *address, NSUInteger size) { munmap(address, size); }];
    if (!_storage) return;
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
        width:_layout.width height:_layout.height mipmapped:NO];
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.usage = MTLTextureUsageShaderRead;
    _texture = [_storage newTextureWithDescriptor:descriptor offset:offset bytesPerRow:_layout.stride];
}
- (CGImageRef)copyFrame {
    BufferLayout layout = self.layout;
    NSMutableData *bytes = [NSMutableData dataWithLength:(NSUInteger)layout.size];
    size_t read = 0;
    if (_mapping) {
        memcpy(bytes.mutableBytes, (const char *)_mapping + layout.offset % getpagesize(), layout.size);
        read = layout.size;
    }
    while (read < layout.size) {
        ssize_t count = pread(self.fd, (char *)bytes.mutableBytes + read,
                             (size_t)layout.size - read, (off_t)(layout.offset + read));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return NULL;
        read += (size_t)count;
    }
    CGDataProviderRef data = CGDataProviderCreateWithCFData((__bridge CFDataRef)bytes);
    if (!data) return NULL;
    CGColorSpaceRef color = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!color) { CGDataProviderRelease(data); return NULL; }
    CGBitmapInfo format = layout.format == 1 ? kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst
                                             : kCGBitmapByteOrder32Big | kCGImageAlphaNoneSkipLast;
    CGImageRef image = CGImageCreate(layout.width, layout.height, 8, 32, layout.stride, color,
                                     format, data, NULL, false, kCGRenderingIntentDefault);
    CGColorSpaceRelease(color);
    CGDataProviderRelease(data);
    return image;
}
@end

@interface ReadyLinuxDisplayPeer : NSObject
@property(nonatomic) int fd;
@property(nonatomic, weak) ReadyLinuxGameView *view;
@property(nonatomic) BOOL usesResidentDisplay;
/// The window the guest put in relative mouse mode (RELATIVE_MOUSE), 0 for none.
@property(atomic) uint32_t relativeWindow;
- (void)run;
- (void)stop;
- (BOOL)send:(uint32_t)type data:(const void *)data length:(size_t)length;
@end

@interface ReadyLinuxGameView ()
@property(nonatomic, readonly) BOOL usesResidentDisplay;
@property(atomic, strong) ReadyLinuxAudioClock *audioClock;
@property(atomic, strong) id<MTLDevice> appleDevice;
- (void)offerTexture:(id<MTLTexture>)texture peer:(ReadyLinuxDisplayPeer *)peer present:(Present)present;
- (void)removePeer:(ReadyLinuxDisplayPeer *)peer;
- (void)offerFrame:(CGImageRef)image peer:(ReadyLinuxDisplayPeer *)peer window:(uint32_t)window;
- (void)hidePeer:(ReadyLinuxDisplayPeer *)peer window:(uint32_t)window;
- (void)activatePeer:(ReadyLinuxDisplayPeer *)peer window:(WindowCreate)window;
- (void)resizePeer:(ReadyLinuxDisplayPeer *)peer window:(WindowCreate)window;
- (void)fillDisplay:(uint32_t [12])display;
- (void)relativeMouseChanged;
@end

static BOOL validSize(uint32_t width, uint32_t height) {
    return width && height && width <= maxDimension && height <= maxDimension;
}

static BOOL readPart(int fd, void *target, size_t length, int *right) {
    char *bytes = target;
    while (length) {
        union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int) * 8)]; } control;
        struct iovec payload = {bytes, length};
        struct msghdr packet = {.msg_iov = &payload, .msg_iovlen = 1,
                                .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
        ssize_t count = recvmsg(fd, &packet, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return NO;
        BOOL valid = !(packet.msg_flags & MSG_CTRUNC);
        for (struct cmsghdr *entry = CMSG_FIRSTHDR(&packet); entry; entry = CMSG_NXTHDR(&packet, entry)) {
            if (entry->cmsg_level != SOL_SOCKET || entry->cmsg_type != SCM_RIGHTS ||
                entry->cmsg_len < CMSG_LEN(0)) { valid = NO; continue; }
            size_t received = (entry->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            for (size_t index = 0; index < received; ++index) {
                int incoming;
                memcpy(&incoming, CMSG_DATA(entry) + index * sizeof(int), sizeof(incoming));
                if (*right < 0 && valid && fcntl(incoming, F_SETFD, FD_CLOEXEC) == 0) *right = incoming;
                else { close(incoming); valid = NO; }
            }
        }
        if (!valid) return NO;
        bytes += count;
        length -= (size_t)count;
    }
    return YES;
}

@implementation ReadyLinuxDisplayPeer {
    NSMutableDictionary<NSNumber *, NSValue *> *_windows;
    NSMutableSet<NSNumber *> *_visible;
    NSMutableSet<NSNumber *> *_fullscreen;
    NSMutableDictionary<NSNumber *, ReadyLinuxFrameBuffer *> *_buffers;
    ReadyLinuxAudio *_audio;
    BOOL _hello;
}

- (WindowCreate)contentWindow:(WindowCreate)window {
    if ([_fullscreen containsObject:@(window.id)]) {
        uint32_t display[12] = {0};
        [self.view fillDisplay:display];
        if (validSize(display[2], display[3])) {
            window.width = display[2];
            window.height = display[3];
        }
    }
    return window;
}

- (BOOL)sendResize:(WindowCreate)window {
    uint32_t size[] = {window.id, window.width, window.height, 1000};
    return [self send:resizeEvent data:size length:sizeof(size)];
}

- (BOOL)send:(uint32_t)type data:(const void *)data length:(size_t)length {
    if (length > maxPayload) return NO;
    char bytes[sizeof(MessageHeader) + maxPayload];
    MessageHeader header = {type, (uint32_t)length};
    memcpy(bytes, &header, sizeof(header));
    if (length) memcpy(bytes + sizeof(header), data, length);
    @synchronized (self) {
        if (_fd < 0) return NO;
        size_t remaining = sizeof(header) + length;
        const char *position = bytes;
        while (remaining) {
            ssize_t sent = send(_fd, position, remaining, 0);
            if (sent < 0 && errno == EINTR) continue;
            if (sent <= 0) { shutdown(_fd, SHUT_RDWR); return NO; }
            remaining -= (size_t)sent;
            position += sent;
        }
    }
    return YES;
}

- (void)stop {
    @synchronized (self) { if (_fd >= 0) shutdown(_fd, SHUT_RDWR); }
}

- (BOOL)admitBuffer:(BufferLayout)layout right:(int *)right {
    if (_buffers.count >= maxBuffers || !layout.id || _buffers[@(layout.id)] ||
        !validSize(layout.width, layout.height) || layout.stride < layout.width * 4 ||
        (layout.format != 1 && layout.format != 2) || layout.reserved ||
        layout.size != (uint64_t)layout.stride * layout.height || layout.size > 64 * 1024 * 1024 ||
        layout.offset > INT64_MAX - layout.size || *right < 0) return NO;
    struct stat status;
    if (fstat(*right, &status) || (!S_ISREG(status.st_mode) && (status.st_mode & S_IFMT) != 0) || status.st_size < 0 ||
        (uint64_t)status.st_size < layout.offset + layout.size) return NO;
    void *mapping = NULL;
    size_t length = 0;
    if (!S_ISREG(status.st_mode)) {
        // Darwin POSIX shared memory descriptors support mmap, not pread.
        const uint64_t delta = layout.offset % getpagesize();
        length = layout.size + delta;
        mapping = mmap(NULL, length, PROT_READ, MAP_SHARED, *right, (off_t)(layout.offset - delta));
        if (mapping == MAP_FAILED) return NO;
    }
    ReadyLinuxFrameBuffer *buffer = [ReadyLinuxFrameBuffer new];
    buffer.mapping = mapping;
    buffer.mappingLength = length;
    buffer.fd = *right;
    buffer.layout = layout;
    [buffer prepareTexture:self.view.appleDevice];
    _buffers[@(layout.id)] = buffer;
    *right = -1;
    return YES;
}

- (BOOL)acceptFrame:(Present)present game:(BOOL)game {
    ReadyLinuxFrameBuffer *buffer = _buffers[@(present.buffer)];
    if (!buffer || !_windows[@(present.window)]) return NO;
    BOOL accepted = !self.view.inputOnly && (game || (!self.usesResidentDisplay && !self.view.requiresGameFrame));
    const BOOL display = accepted && [_visible containsObject:@(present.window)];
    if (display && game && buffer.texture) {
        [self.view offerTexture:buffer.texture peer:self present:present];
        return YES;
    }
    CGImageRef image = display ? [buffer copyFrame] : NULL;
    if (image) {
        [self.view offerFrame:image peer:self window:present.window];
        CGImageRelease(image);
    }
    // 'shown' and the presentation clock are zero because AppKit commits
    // asynchronously. The release is safe once the pixels have been copied.
    Presented reply = {.window = present.window, .buffer = present.buffer, .serial = present.serial,
                       .clientTime = present.time, .received = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)};
    Release release = {present.buffer, 0, present.serial};
    return [self send:presentedEvent data:&reply length:sizeof(reply)] &&
           [self send:releaseEvent data:&release length:sizeof(release)];
}

- (BOOL)receive:(MessageHeader)message bytes:(const void *)bytes right:(int *)right {
    if (!_hello) {
        uint32_t version;
        if (message.type != hello || message.length != 8 || *right >= 0) return NO;
        memcpy(&version, bytes, sizeof(version));
        if (version != 1) return NO;
        _hello = YES;
        uint32_t display[] = {1, (uint32_t)getpid(), 1280, 720, 60, 1000, 0, 0, 1280, 720, 1280, 720};
        [self.view fillDisplay:display];
        return [self send:helloReply data:display length:sizeof(display)];
    }
    if ((message.type >= audioOpen && message.type <= audioClose) || message.type == audioOpenInput) {
        if (!_audio) _audio = [[ReadyLinuxAudio alloc] initWithClock:self.view.audioClock];
        // The receive loop closes the fd after mmap. The driver's sync
        // request waits for an optional error followed by its PING reply.
        int32_t result = [_audio request:message.type data:bytes length:message.length fd:*right];
        if (!result) return YES;
        struct { uint32_t request; int32_t code; } error = {message.type, result};
        return [self send:errorEvent data:&error length:sizeof(error)];
    }
    if (*right >= 0 && message.type != attachBuffer && message.type != appIcon && message.type != cursorDefine)
        return NO;
    switch (message.type) {
    case createWindow: {
        WindowCreate window;
        if (message.length < sizeof(window) || _windows.count >= maxWindows) return NO;
        memcpy(&window, bytes, sizeof(window));
        if (!window.id || !validSize(window.width, window.height) || _windows[@(window.id)]) return NO;
        _windows[@(window.id)] = [NSValue valueWithBytes:&window objCType:@encode(WindowCreate)];
        return YES;
    }
    case showWindow: {
        WindowFlag flag;
        if (message.length != sizeof(flag)) return NO;
        memcpy(&flag, bytes, sizeof(flag));
        NSValue *entry = _windows[@(flag.id)];
        if (!entry || flag.value > 2) return NO;
        if (!flag.value) {
            [_visible removeObject:@(flag.id)];
            [self.view hidePeer:self window:flag.id];
            return YES;
        }
        [_visible addObject:@(flag.id)];
        WindowCreate window;
        [entry getValue:&window size:sizeof(window)];
        window = [self contentWindow:window];
        if (![self sendResize:window]) return NO;
        if (self.usesResidentDisplay && flag.value == 1 && !(window.style & noActivate))
            [self.view activatePeer:self window:window];
        return YES;
    }
    case focusWindow: {
        if (!self.usesResidentDisplay) return YES;
        uint32_t id;
        if (message.length != sizeof(id)) return NO;
        memcpy(&id, bytes, sizeof(id));
        NSValue *entry = _windows[@(id)];
        if (entry && [_visible containsObject:@(id)]) {
            WindowCreate window;
            [entry getValue:&window size:sizeof(window)];
            if (!(window.style & noActivate)) [self.view activatePeer:self window:[self contentWindow:window]];
        }
        return YES;
    }
    case setStyle: {
        if (!self.usesResidentDisplay) return YES;
        WindowFlag flag;
        if (message.length != sizeof(flag)) return NO;
        memcpy(&flag, bytes, sizeof(flag));
        NSValue *entry = _windows[@(flag.id)];
        if (entry) {
            WindowCreate window;
            [entry getValue:&window size:sizeof(window)];
            window.style = flag.value;
            _windows[@(window.id)] = [NSValue valueWithBytes:&window objCType:@encode(WindowCreate)];
            if (window.style & noActivate) [self.view hidePeer:self window:window.id];
        }
        return YES;
    }
    case setFrame: {
        if (!self.usesResidentDisplay) return YES;
        WindowFrame frame;
        if (message.length != sizeof(frame)) return NO;
        memcpy(&frame, bytes, sizeof(frame));
        NSValue *entry = _windows[@(frame.id)];
        if (!(frame.flags & frameSize) || !entry || !validSize(frame.width, frame.height)) return YES;
        WindowCreate window;
        [entry getValue:&window size:sizeof(window)];
        if (window.width == frame.width && window.height == frame.height) return YES;
        window.width = frame.width;
        window.height = frame.height;
        _windows[@(window.id)] = [NSValue valueWithBytes:&window objCType:@encode(WindowCreate)];
        window = [self contentWindow:window];
        [self.view resizePeer:self window:window];
        return [self sendResize:window];
    }
    case fullscreen: {
        if (!self.usesResidentDisplay) return YES;
        WindowFlag flag;
        if (message.length != sizeof(flag)) return NO;
        memcpy(&flag, bytes, sizeof(flag));
        if (flag.value > 1) return NO;
        NSNumber *key = @(flag.id);
        NSValue *entry = _windows[key];
        if (!entry || [_fullscreen containsObject:key] == (BOOL)flag.value) return YES;
        if (flag.value) [_fullscreen addObject:key];
        else [_fullscreen removeObject:key];
        WindowCreate window;
        [entry getValue:&window size:sizeof(window)];
        window = [self contentWindow:window];
        [self.view resizePeer:self window:window];
        return [self sendResize:window];
    }
    case destroyWindow:
    case detachBuffer: {
        uint32_t id;
        if (message.length != sizeof(id)) return NO;
        memcpy(&id, bytes, sizeof(id));
        if (message.type == detachBuffer) [_buffers removeObjectForKey:@(id)];
        else {
            // The window leaves relative mode with it; the next window may get its id.
            if (id && self.relativeWindow == id) {
                self.relativeWindow = 0;
                [self.view relativeMouseChanged];
            }
            [self.view hidePeer:self window:id];
            [_visible removeObject:@(id)];
            [_fullscreen removeObject:@(id)];
            [_windows removeObjectForKey:@(id)];
        }
        return YES;
    }
    case attachBuffer: {
        BufferLayout layout;
        if (message.length != sizeof(layout)) return NO;
        memcpy(&layout, bytes, sizeof(layout));
        return [self admitBuffer:layout right:right];
    }
    case presentBuffer: {
        Present present;
        if (message.length != sizeof(present)) return NO;
        memcpy(&present, bytes, sizeof(present));
        return [self acceptFrame:present game:NO];
    }
    case presentRegion: {
        Region region;
        if (message.length != sizeof(region)) return NO;
        memcpy(&region, bytes, sizeof(region));
        if (!region.width && !region.height) return YES;
        if (!validSize(region.width, region.height)) return NO;
        return [self acceptFrame:region.present game:YES];
    }
    case ping:
        return message.length == 16 && [self send:pong data:bytes length:message.length];
    case relativeMouse: {
        // wineobelisk.drv asks for it while the game hides its cursor and clips it, or hides it
        // over a fullscreen window (update_relative_mouse). Like the reference server it takes
        // effect only while the window has focus and shows frames; the client is not told.
        WindowFlag flag;
        if (message.length != sizeof(flag)) return NO;
        memcpy(&flag, bytes, sizeof(flag));
        if (flag.value) self.relativeWindow = flag.id;
        else if (self.relativeWindow == flag.id) self.relativeWindow = 0;
        [self.view relativeMouseChanged];
        return YES;
    }
    case cursorVisible: case cursorClip: case cursorWarp:
        // Games that capture the mouse (hidden cursor and a clip, or hidden over a fullscreen
        // window) reach relative mode above, where wineobelisk.drv needs neither: its
        // SetCursorPos is a no-op then and win32u keeps Wine's cursor inside the clip. Outside
        // relative mode the Mac pointer is not moved for the guest. This view is only a proxy of
        // the game image (letterboxed, or stretched from the monitor of Direct Display), so a
        // screen position of the guest has no exact Mac place; the next motion event brings
        // Wine's cursor back to the pointer, and wineobelisk.drv drops motion older than its warp.
    case setTitle: case setFrameRate: case minimizeWindow:
    case appIcon: case cursorDefine: case cursorSet: case screenSaver:
        // The Ready window owns chrome, cursor and Dock identity.
        return YES;
    default: {
        struct { uint32_t request; int32_t code; } error = {message.type, -38}; // Linux ENOSYS
        return [self send:errorEvent data:&error length:sizeof(error)];
    }
    }
}

- (void)run {
    _windows = [NSMutableDictionary dictionary];
    _visible = [NSMutableSet set];
    if (self.usesResidentDisplay) _fullscreen = [NSMutableSet set];
    _buffers = [NSMutableDictionary dictionary];
    for (;;) @autoreleasepool {
        MessageHeader message;
        char bytes[maxPayload];
        int right = -1;
        BOOL valid = readPart(_fd, &message, sizeof(message), &right) && message.length <= sizeof(bytes) &&
                     readPart(_fd, bytes, message.length, &right) && [self receive:message bytes:bytes right:&right];
        if (right >= 0) close(right);
        if (!valid) break;
    }
    @synchronized (self) { close(_fd); _fd = -1; }
    _audio = nil; // Stop even if the guest vanished without AUDIO_CLOSE.
    [self.view removePeer:self];
    [_buffers removeAllObjects];
}
@end

// One pending frame per Ready game view. A replacement has not been
// submitted to Metal and can go back to Wine immediately.
@interface ReadyLinuxPendingFrame : NSObject
@property(nonatomic, strong) id<MTLTexture> texture;
@property(nonatomic, strong) ReadyLinuxDisplayPeer *peer;
@property(nonatomic) Presented timing;
@property(nonatomic) uint64_t windowEpoch;
- (void)releaseBuffer:(BOOL)consumed;
- (void)presentedAt:(uint64_t)time;
@end

@implementation ReadyLinuxPendingFrame
- (void)releaseBuffer:(BOOL)consumed {
    Release message = {_timing.buffer, consumed, _timing.serial};
    [_peer send:releaseEvent data:&message length:sizeof(message)];
}
- (void)presentedAt:(uint64_t)time {
    Presented message = _timing;
    message.shown = time;
    [_peer send:presentedEvent data:&message length:sizeof(message)];
}
@end

#if DEBUG
static int readyLinuxCompareTimes(const void *first, const void *second) {
    uint64_t a = *(const uint64_t *)first, b = *(const uint64_t *)second;
    return (a > b) - (a < b);
}
#endif

@interface ReadyLinuxInputWindow : NSObject
@property(nonatomic, strong) ReadyLinuxDisplayPeer *peer;
@property(nonatomic) WindowCreate window;
@end
@implementation ReadyLinuxInputWindow
@end

@implementation ReadyLinuxGameView {
    dispatch_source_t _listener;
    dispatch_queue_t _input;
    NSMutableSet<ReadyLinuxDisplayPeer *> *_peers;
    NSString *_guestHost;
    BOOL _stopped, _drawPending, _announced;
    ReadyLinuxPendingFrame *_pendingMetal;
    CAMetalLayer *_gameLayer;
    CADisplayLink *_clock;
    id<MTLCommandQueue> _graphics;
    id<MTLRenderPipelineState> _pipeline;
    uint32_t _replaced;
    uint64_t _windowEpoch;
    uint32_t _completedBeforeFirstFrame;
#if DEBUG
    unsigned _clientFrames, _layerUpdates;
    unsigned _gpuFrames, _shownFrames;
    uint64_t _shownTime[120], _toDisplay[120], _toEncode[120], _fromEncode[120];
    unsigned _measurements;
#endif
    id _latestFrame;
    ReadyLinuxDisplayPeer *_latestPeer;
    uint32_t _latestWindow;
    __weak ReadyLinuxDisplayPeer *_activePeer;
    uint32_t _activeWindow;
    NSMutableArray<ReadyLinuxInputWindow *> *_inputWindows;
    BOOL _residentDisplayPresented, _guestFocused, _closeRequested;
    uint32_t _displayWidth, _displayHeight, _displayScale;
    uint32_t _residentWidth, _residentHeight, _residentRefreshHz;
    NSMutableIndexSet *_heldKeys;
    NSMutableIndexSet *_heldButtons;
    NSPoint _lastPointer;
    NSMutableArray *_windowObservers;
    NSTrackingArea *_tracking;
    BOOL _relativeActive; // pointer detached and hidden for the guest's relative mouse
}

- (instancetype)initWithFrame:(NSRect)frame socketDirectory:(NSString *)directory
                guestHostPath:(NSString *)guestHost error:(NSError **)error {
    if (!(self = [super initWithFrame:frame])) return nil;
    _peers = [NSMutableSet set];
    _heldKeys = [NSMutableIndexSet indexSet];
    _heldButtons = [NSMutableIndexSet indexSet];
    _inputWindows = [NSMutableArray array];
    _windowObservers = [NSMutableArray array];
    // Input leaves the main thread at once and must not wait behind utility work.
    _input = dispatch_queue_create("ready.linux.input",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    self.wantsLayer = YES;
    self.layer.backgroundColor = NSColor.blackColor.CGColor;
    self.layer.contentsGravity = kCAGravityResizeAspect;

    guestHost = guestHost.stringByResolvingSymlinksInPath;
    const char *root = directory.fileSystemRepresentation;
    char canonical[PATH_MAX];
    struct stat status;
    int failure = EINVAL;
    if (directory.isAbsolutePath && guestHost.isAbsolutePath &&
        realpath(root, canonical) && strcmp(root, canonical) == 0 &&
        lstat(root, &status) == 0 && S_ISDIR(status.st_mode) && status.st_uid == geteuid() &&
        (status.st_mode & 077) == 0) {
        NSString *path = [directory stringByAppendingPathComponent:@"wsd.sock"];
        struct sockaddr_un address = {.sun_family = AF_UNIX};
        const char *name = path.fileSystemRepresentation;
        if (strlcpy(address.sun_path, name, sizeof(address.sun_path)) < sizeof(address.sun_path)) {
            address.sun_len = SUN_LEN(&address);
            int fd = socket(AF_UNIX, SOCK_STREAM, 0);
            if (fd >= 0) {
                BOOL bound = fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fcntl(fd, F_SETFL, O_NONBLOCK) == 0 &&
                             bind(fd, (struct sockaddr *)&address, address.sun_len) == 0;
                if (bound && chmod(name, 0600) == 0 && listen(fd, maxPeers) == 0) {
                    _guestHost = [guestHost copy];
                    dispatch_queue_t queue = dispatch_queue_create("ready.linux.display.accept", DISPATCH_QUEUE_SERIAL);
                    _listener = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, queue);
                    __weak ReadyLinuxGameView *weakSelf = self;
                    dispatch_source_set_event_handler(_listener, ^{ [weakSelf acceptPeer:fd]; });
                    dispatch_source_set_cancel_handler(_listener, ^{
                        close(fd);
                        unlink(path.fileSystemRepresentation);
                    });
                    dispatch_resume(_listener);
                    return self;
                }
                failure = errno;
                close(fd);
                if (bound) unlink(name);
            } else failure = errno;
        } else failure = ENAMETOOLONG;
    }
    if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:failure userInfo:nil];
    return nil;
}

- (void)prepareAudioClockWithTelemetryPath:(NSString *)path {
    if (!NSThread.isMainThread || _stopped || self.audioClock || !path.length) return;
    self.audioClock = [[ReadyLinuxAudioClock alloc] initWithTelemetryPath:path];
}

- (void)acceptPeer:(int)listener {
    int fd = accept(listener, NULL, NULL);
    if (fd < 0) return;
    uid_t uid;
    gid_t gid;
    pid_t pid = 0;
    socklen_t capacity = sizeof(pid);
    char image[PROC_PIDPATHINFO_MAXSIZE] = {0};
    int one = 1;
    const struct timeval writeTimeout = {.tv_sec = 0, .tv_usec = 200000};
    if (getpeereid(fd, &uid, &gid) || uid != geteuid() ||
        getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &capacity) || pid <= 0 ||
        proc_pidpath(pid, image, sizeof(image)) <= 0 || strcmp(image, _guestHost.fileSystemRepresentation) ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) || fcntl(fd, F_SETFL, 0) ||
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &writeTimeout, sizeof(writeTimeout))) {
        close(fd);
        return;
    }
    ReadyLinuxDisplayPeer *peer = [ReadyLinuxDisplayPeer new];
    peer.fd = fd;
    peer.view = self;
    @synchronized (self) {
        if (_stopped || _peers.count >= maxPeers) { close(fd); return; }
        peer.usesResidentDisplay = _residentWidth != 0;
        [_peers addObject:peer];
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ [peer run]; });
}

- (BOOL)enableApplePresentation {
    if (!NSThread.isMainThread || self.usesResidentDisplay || _clock || _stopped) return NO;
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) return NO;
    NSString *source =
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "struct V { float4 position [[position]]; float2 uv; };\n"
         "vertex V ready_vertex(uint i [[vertex_id]]) { float2 p(float((i << 1) & 2), float(i & 2));"
         " return {float4(p.x * 2 - 1, 1 - p.y * 2, 0, 1), p}; }\n"
         "fragment float4 ready_fragment(V v [[stage_in]], texture2d<float> image [[texture(0)]]) {"
         " constexpr sampler s(filter::linear, address::clamp_to_edge); return float4(image.sample(s, v.uv).rgb, 1); }\n";
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    if (!library) return NO;
    MTLRenderPipelineDescriptor *pipeline = [MTLRenderPipelineDescriptor new];
    pipeline.vertexFunction = [library newFunctionWithName:@"ready_vertex"];
    pipeline.fragmentFunction = [library newFunctionWithName:@"ready_fragment"];
    pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    _pipeline = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
    _graphics = [device newCommandQueue];
    if (!_graphics || !_pipeline) return NO;
    _gameLayer = [CAMetalLayer layer];
    _gameLayer.device = device;
    _gameLayer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    _gameLayer.framebufferOnly = YES;
    _gameLayer.opaque = YES;
    _gameLayer.maximumDrawableCount = 2;
    _gameLayer.displaySyncEnabled = YES;
    _gameLayer.allowsNextDrawableTimeout = YES;
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    _gameLayer.colorspace = space;
    if (space) CGColorSpaceRelease(space);
    [self.layer insertSublayer:_gameLayer atIndex:0];
    _clock = [self displayLinkWithTarget:self selector:@selector(presentNextTexture:)];
    [_clock addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    self.appleDevice = device;
    return YES;
}

- (BOOL)hasPresentedFrame {
    // The WSD input endpoint never receives the Vulkan image. Only the
    // generation-matched Qt completion can confirm a resident frame.
    return self.usesResidentDisplay ? _residentDisplayPresented : _announced;
}

- (void)offerTexture:(id<MTLTexture>)texture peer:(ReadyLinuxDisplayPeer *)peer present:(Present)present {
    ReadyLinuxPendingFrame *next = [ReadyLinuxPendingFrame new];
    next.texture = texture;
    next.peer = peer;
    next.timing = (Presented){.window = present.window, .buffer = present.buffer, .serial = present.serial,
        .clientTime = present.time, .received = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)};
    ReadyLinuxPendingFrame *prior;
    @synchronized (self) {
        if (_stopped) return;
        void (^accepted)(uint64_t) = self.frameAccepted;
        if (accepted) accepted(next.timing.received);
        prior = _pendingMetal;
        next.windowEpoch = _windowEpoch;
        _pendingMetal = next;
        if (prior) _replaced++;
#if DEBUG
        ++_clientFrames;
#endif
    }
    [prior releaseBuffer:NO];
}

- (void)positionGameLayer:(CGSize)size {
    const CGSize bounds = self.bounds.size;
    if (!_gameLayer || size.width <= 0 || size.height <= 0 || bounds.width <= 0 || bounds.height <= 0) return;
    const CGFloat scale = MIN(bounds.width / size.width, bounds.height / size.height);
    CGSize fit = CGSizeMake(size.width * scale, size.height * scale);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _gameLayer.frame = CGRectMake((bounds.width - fit.width) / 2, (bounds.height - fit.height) / 2, fit.width, fit.height);
    _gameLayer.contentsScale = self.window.backingScaleFactor ?: 1;
    if (!CGSizeEqualToSize(_gameLayer.drawableSize, size)) _gameLayer.drawableSize = size;
    _gameLayer.hidden = NO;
    [CATransaction commit];
}

- (void)presentNextTexture:(CADisplayLink *)clock {
    ReadyLinuxPendingFrame *frame;
    Presented timing;
    @synchronized (self) {
        if (_stopped || !_pendingMetal || clock != _clock) return;
        frame = _pendingMetal;
        _pendingMetal = nil;
        timing = frame.timing;
        timing.replaced = _replaced;
        _replaced = 0;
    }
    [self positionGameLayer:CGSizeMake(frame.texture.width, frame.texture.height)];
    id<CAMetalDrawable> drawable = [_gameLayer nextDrawable];
    id<MTLCommandBuffer> command = drawable ? [_graphics commandBuffer] : nil;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> render = [command renderCommandEncoderWithDescriptor:pass];
    if (!render) {
        dispatch_async(_input, ^{ [frame releaseBuffer:NO]; [frame presentedAt:0]; });
        return;
    }
    timing.encoded = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    frame.timing = timing;
    [render setRenderPipelineState:_pipeline];
    [render setFragmentTexture:frame.texture atIndex:0];
    [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [render endEncoding];
    __weak ReadyLinuxGameView *weakSelf = self;
    dispatch_queue_t replies = _input;
    [command addCompletedHandler:^(id<MTLCommandBuffer> result) {
        BOOL consumed = result.status == MTLCommandBufferStatusCompleted;
        ReadyLinuxGameView *view = weakSelf;
        if (consumed && view) __atomic_fetch_add(&view->_completedBeforeFirstFrame, 1, __ATOMIC_RELAXED);
        dispatch_async(replies, ^{ [frame releaseBuffer:consumed]; });
    }];
    [drawable addPresentedHandler:^(id<MTLDrawable> output) {
        uint64_t time = output.presentedTime > 0 ? (uint64_t)(output.presentedTime * 1.0e9) : 0;
        dispatch_async(replies, ^{ [frame presentedAt:time]; });
        dispatch_async(dispatch_get_main_queue(), ^{
            ReadyLinuxGameView *view = weakSelf;
            if (!view || view->_stopped) return;
            @synchronized (view) {
                if (frame.windowEpoch != view->_windowEpoch || ![view->_peers containsObject:frame.peer]) return;
            }
            if (view.frameDisplayed) view.frameDisplayed(time);
            if (!time) {
                NSWindow *window = view.window;
                if (!view->_announced && view.renderedFrameUnconfirmed &&
                    __atomic_load_n(&view->_completedBeforeFirstFrame, __ATOMIC_RELAXED) >= 30 &&
                    window.isVisible && window.isOnActiveSpace &&
                    (window.occlusionState & NSWindowOcclusionStateVisible) &&
                    !view.isHiddenOrHasHiddenAncestor && !view->_gameLayer.hidden) {
                    [view selectPeer:frame.peer window:timing.window];
                    view->_announced = YES;
                    fprintf(stderr, "READY_LINUX_FRAME rendered=1 presented=0 fallback=unconfirmed\n");
                    view.renderedFrameUnconfirmed();
                }
                return;
            }
#if DEBUG
            ++view->_shownFrames;
            if (view->_measurements < 120 && time >= timing.encoded && timing.encoded >= timing.received) {
                view->_shownTime[view->_measurements] = time;
                view->_toEncode[view->_measurements] = timing.encoded - timing.received;
                view->_fromEncode[view->_measurements] = time - timing.encoded;
                view->_toDisplay[view->_measurements++] = time - timing.received;
            }
#endif
            [view selectPeer:frame.peer window:timing.window];
            if (!view->_announced) {
                view->_announced = YES;
                if (view.firstFrame) view.firstFrame();
            }
        });
    }];
    [command presentDrawable:drawable];
    [command commit];
#if DEBUG
    ++_layerUpdates;
    ++_gpuFrames;
#endif
}

- (void)offerFrame:(CGImageRef)image peer:(ReadyLinuxDisplayPeer *)peer window:(uint32_t)window {
    @synchronized (self) {
        if (_stopped) return;
#if DEBUG
        ++_clientFrames;
#endif
        void (^accepted)(uint64_t) = self.frameAccepted;
        if (accepted) accepted(clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        _latestFrame = (__bridge id)image;
        _latestPeer = peer;
        _latestWindow = window;
        if (_drawPending) return;
        _drawPending = YES;
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        id frame;
        ReadyLinuxDisplayPeer *owner;
        uint32_t window;
        @synchronized (self) {
            self->_drawPending = NO;
            if (self->_stopped || !self->_latestFrame) return;
            frame = self->_latestFrame;
            owner = self->_latestPeer;
            window = self->_latestWindow;
            self->_latestFrame = nil;
            self->_latestPeer = nil;
        }
        if (self.usesResidentDisplay) {
            if (self.residentFrame) self.residentFrame((__bridge CGImageRef)frame);
            return;
        }
        BOOL changed = self->_activePeer != owner || self->_activeWindow != window;
        if (changed) [self sendFocus:NO];
        self->_activePeer = owner;
        self->_activeWindow = window;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        self->_gameLayer.hidden = YES;
        self.layer.contents = frame;
        [CATransaction commit];
#if DEBUG
        ++self->_layerUpdates;
#endif
        if (changed && self.window.isKeyWindow && !self.overlayVisible) [self sendFocus:YES];
        if (!self->_announced) {
            self->_announced = YES;
            if (self.firstFrame) self.firstFrame();
        }
    });
}

- (BOOL)configureResidentDisplayWidth:(uint32_t)width height:(uint32_t)height refreshHz:(uint32_t)refreshHz {
    if (!validSize(width, height) || refreshHz == 0 || refreshHz > 1000) return NO;
    @synchronized (self) {
        if (_stopped || _peers.count || _residentWidth) return NO;
        _residentWidth = width;
        _residentHeight = height;
        _residentRefreshHz = refreshHz;
    }
    return YES;
}

- (BOOL)usesResidentDisplay { return _residentWidth != 0; }

- (void)selectPeer:(ReadyLinuxDisplayPeer *)peer window:(uint32_t)window {
    if (_activePeer == peer && _activeWindow == window) return;
    [self sendFocus:NO];
    _activePeer = peer;
    _activeWindow = window;
    _lastPointer = NSZeroPoint;
    if (self.usesResidentDisplay || (self.window.isKeyWindow && !self.overlayVisible))
        [self sendFocus:YES];
}

- (void)residentDisplayDidPresent {
    if (!self.usesResidentDisplay) return;
    _residentDisplayPresented = YES;
    [self sendFocus:YES];
}

- (void)requestGuestClose {
    // WSD EV_CLOSE asks the original window to close. The peer owns the
    // decision and sends WINDOW_DESTROY when its teardown is complete.
    if (!self.usesResidentDisplay) {
        ReadyLinuxDisplayPeer *peer = _activePeer;
        uint32_t window = _activeWindow;
        if (!peer || !window) {
            ReadyLinuxInputWindow *latest = _inputWindows.lastObject;
            peer = latest.peer;
            window = latest.window.id;
        }
        fprintf(stderr, "READY_LINUX_CLOSE requested windows=%lu target=%u\n",
                (unsigned long)_inputWindows.count, window);
        if (peer && window) dispatch_async(_input, ^{
            BOOL sent = [peer send:closeEvent data:&window length:sizeof(window)];
            fprintf(stderr, "READY_LINUX_CLOSE sent=%d\n", sent);
        });
        return;
    }
    if (_closeRequested) return;
    _closeRequested = YES;
    // Deliver the normal WSD close request to the focused game window first.
    // Keep diagnostics free of titles, arguments and account information.
    NSArray<ReadyLinuxInputWindow *> *targets = [_inputWindows copy];
    fprintf(stderr, "READY_LINUX_CLOSE requested windows=%lu presented=%d\n",
            (unsigned long)targets.count, _residentDisplayPresented);
    for (ReadyLinuxInputWindow *target in targets.reverseObjectEnumerator) {
        ReadyLinuxDisplayPeer *peer = target.peer;
        uint32_t window = target.window.id;
        dispatch_async(_input, ^{
            BOOL sent = [peer send:closeEvent data:&window length:sizeof(window)];
            fprintf(stderr, "READY_LINUX_CLOSE sent=%d\n", sent);
        });
    }
}

- (NSUInteger)inputWindowIndex:(ReadyLinuxDisplayPeer *)peer window:(uint32_t)window {
    return [_inputWindows indexOfObjectPassingTest:^BOOL(ReadyLinuxInputWindow *target, NSUInteger index, BOOL *stop) {
        return target.peer == peer && (!window || target.window.id == window);
    }];
}

- (void)activatePeer:(ReadyLinuxDisplayPeer *)peer window:(WindowCreate)window {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self->_stopped) return;
        NSUInteger index = [self inputWindowIndex:peer window:window.id];
        if (index != NSNotFound) [self->_inputWindows removeObjectAtIndex:index];
        ReadyLinuxInputWindow *target = [ReadyLinuxInputWindow new];
        target.peer = peer;
        target.window = window;
        [self->_inputWindows addObject:target];
        [self selectPeer:peer window:window.id];
    });
}

- (void)resizePeer:(ReadyLinuxDisplayPeer *)peer window:(WindowCreate)window {
    dispatch_async(dispatch_get_main_queue(), ^{
        NSUInteger index = [self inputWindowIndex:peer window:window.id];
        if (index != NSNotFound) self->_inputWindows[index].window = window;
    });
}

- (void)hidePeer:(ReadyLinuxDisplayPeer *)peer window:(uint32_t)window {
    ReadyLinuxPendingFrame *dropped = nil;
    @synchronized (self) {
        ++_windowEpoch;
        if (_pendingMetal.peer == peer && (!window || _pendingMetal.timing.window == window)) {
            dropped = _pendingMetal;
            _pendingMetal = nil;
        }
        if (_latestPeer == peer && (!window || _latestWindow == window)) {
            _latestFrame = nil;
            _latestPeer = nil;
        }
    }
    [dropped releaseBuffer:NO];
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self.usesResidentDisplay) {
            BOOL hadWindows = self->_inputWindows.count != 0;
            NSUInteger index;
            while ((index = [self inputWindowIndex:peer window:window]) != NSNotFound)
                [self->_inputWindows removeObjectAtIndex:index];
            if (self->_closeRequested && hadWindows && !self->_inputWindows.count)
                fprintf(stderr, "READY_LINUX_CLOSE windows-retired=1\n");
            ReadyLinuxInputWindow *target = self->_inputWindows.lastObject;
            [self selectPeer:target.peer window:target ? target.window.id : 0];
            [self updateRelativeMouse];
            return;
        }
        if (self->_activePeer != peer || (window && self->_activeWindow != window)) return;
        [self sendFocus:NO];
        self->_activePeer = nil;
        self->_activeWindow = 0;
        self.layer.contents = nil;
        self->_gameLayer.hidden = YES;
        [self updateRelativeMouse];
    });
}

- (void)removePeer:(ReadyLinuxDisplayPeer *)peer {
    @synchronized (self) { [_peers removeObject:peer]; }
    [self hidePeer:peer window:0];
}

- (void)sendFocus:(BOOL)focused {
    [self sendFocusState:focused];
    [self updateRelativeMouse];
}

- (void)relativeMouseChanged {
    dispatch_async(dispatch_get_main_queue(), ^{ [self updateRelativeMouse]; });
}

// Relative mode needs the guest's request for the window that has input, and the same focus
// as the rest of the input: key window, this view first responder, no overlay, a live session.
- (BOOL)wantsRelativeMouse {
    ReadyLinuxDisplayPeer *peer = _activePeer;
    NSWindow *window = self.window;
    if (_stopped || !peer || !_activeWindow || peer.relativeWindow != _activeWindow || !window ||
        !window.isKeyWindow || window.firstResponder != self || self.overlayVisible || !NSApp.isActive) return NO;
    return !self.usesResidentDisplay || (_guestFocused && _inputWindows.lastObject);
}

// Main thread. The pointer stands still and hidden while the game reads deltas; every way out
// (request off, focus or key window lost, overlay, window gone, session stopped) gives it back.
- (void)updateRelativeMouse {
    const BOOL wanted = [self wantsRelativeMouse];
    if (wanted == _relativeActive) return;
    if (wanted) {
        // A click must land in this view, not where the pointer happened to rest.
        NSWindow *window = self.window;
        NSRect frame = [window convertRectToScreen:[self convertRect:self.visibleRect toView:nil]];
        NSScreen *primary = NSScreen.screens.firstObject;
        if (!NSIsEmptyRect(frame) && primary && !NSPointInRect(NSEvent.mouseLocation, frame))
            CGWarpMouseCursorPosition(CGPointMake(NSMidX(frame), NSMaxY(primary.frame) - NSMidY(frame)));
        if (!ReadyMousePointerDetach()) return;
        [NSCursor hide];
    } else {
        ReadyMousePointerAttach();
        [NSCursor unhide];
    }
    _relativeActive = wanted;
    fprintf(stderr, "READY_LINUX_RELATIVE_MOUSE %d\n", wanted);
}

- (void)sendFocusState:(BOOL)focused {
    ReadyLinuxDisplayPeer *peer = _activePeer;
    WindowFlag flag = {_activeWindow, focused};
    if (!peer || !flag.id) return;
    if (self.usesResidentDisplay) {
        focused = focused && !self.overlayVisible && self.window.isKeyWindow && self.window.firstResponder == self &&
                  _residentDisplayPresented;
        if (focused == _guestFocused) return;
        _guestFocused = focused;
        flag.value = focused;
    }
    NSIndexSet *released = focused ? nil : [_heldKeys copy];
    NSIndexSet *buttons = focused ? nil : [_heldButtons copy];
    NSPoint last = _lastPointer;
    if (!focused) {
        [_heldKeys removeAllIndexes];
        [_heldButtons removeAllIndexes];
    }
    dispatch_async(_input, ^{
        [released enumerateIndexesUsingBlock:^(NSUInteger code, BOOL *stop) {
            Key key = {flag.id, 0, (uint32_t)code, 0, clock_gettime_nsec_np(CLOCK_UPTIME_RAW)};
            [peer send:keyEvent data:&key length:sizeof(key)];
        }];
        [buttons enumerateIndexesUsingBlock:^(NSUInteger buttonID, BOOL *stop) {
            Button button = {flag.id, (uint32_t)buttonID, 0, 0, last.x, last.y,
                             clock_gettime_nsec_np(CLOCK_UPTIME_RAW)};
            [peer send:buttonEvent data:&button length:sizeof(button)];
        }];
        [peer send:focusEvent data:&flag length:sizeof(flag)];
    });
}

- (void)setOverlayVisible:(BOOL)visible {
    if (_overlayVisible == visible) return;
    _overlayVisible = visible;
    [self sendFocus:!visible && self.window.isKeyWindow];
}

- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)becomeFirstResponder {
    // AppKit commits firstResponder after this callback returns.
    if (self.usesResidentDisplay) dispatch_async(dispatch_get_main_queue(), ^{ [self sendFocus:YES]; });
    else {
        if (!self.overlayVisible) [self sendFocus:YES];
        dispatch_async(dispatch_get_main_queue(), ^{ [self updateRelativeMouse]; });
    }
    return YES;
}
- (BOOL)resignFirstResponder {
    [self sendFocus:NO];
    dispatch_async(dispatch_get_main_queue(), ^{ [self updateRelativeMouse]; });
    return YES;
}

- (void)removeWindowObservers {
    for (id observer in _windowObservers) [NSNotificationCenter.defaultCenter removeObserver:observer];
    [_windowObservers removeAllObjects];
}

- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    [self removeWindowObservers];
    [self updateDisplaySize];
    [self updateRelativeMouse];
    if (!self.window) return;
    __weak ReadyLinuxGameView *weakSelf = self;
    for (NSNotificationName name in @[NSWindowDidBecomeKeyNotification, NSWindowDidResignKeyNotification]) {
        id observer = [NSNotificationCenter.defaultCenter addObserverForName:name object:self.window
                                                    queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
            ReadyLinuxGameView *view = weakSelf;
            BOOL active = [note.name isEqualToString:NSWindowDidBecomeKeyNotification];
            [view sendFocus:active && !view.overlayVisible && view.window.firstResponder == view];
        }];
        [_windowObservers addObject:observer];
    }
}

- (void)updateDisplaySize {
    if (_gameLayer && !_gameLayer.hidden) [self positionGameLayer:_gameLayer.drawableSize];
    CGFloat scale = self.window.backingScaleFactor ?: 1;
    @synchronized (self) {
        _displayWidth = (uint32_t)MAX(1, MIN(maxDimension, self.bounds.size.width * scale));
        _displayHeight = (uint32_t)MAX(1, MIN(maxDimension, self.bounds.size.height * scale));
        _displayScale = (uint32_t)(scale * 1000);
    }
}

- (void)setFrameSize:(NSSize)size { [super setFrameSize:size]; [self updateDisplaySize]; }
- (void)viewDidChangeBackingProperties { [super viewDidChangeBackingProperties]; [self updateDisplaySize]; }
- (void)fillDisplay:(uint32_t [12])display {
    @synchronized (self) {
        if (_residentWidth) {
            display[2] = display[8] = display[10] = _residentWidth;
            display[3] = display[9] = display[11] = _residentHeight;
            display[4] = _residentRefreshHz;
            return;
        }
        if (!_displayWidth || !_displayHeight) return;
        display[2] = display[8] = display[10] = _displayWidth;
        display[3] = display[9] = display[11] = _displayHeight;
        display[5] = _displayScale;
    }
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_tracking) [self removeTrackingArea:_tracking];
    _tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect
                    options:NSTrackingMouseMoved | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect
                      owner:self userInfo:nil];
    [self addTrackingArea:_tracking];
}

- (BOOL)pointForEvent:(NSEvent *)event point:(NSPoint *)location {
    if (!_activePeer || !self.window.isKeyWindow || self.overlayVisible) return NO;
    NSRect bounds = self.bounds;
    NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    CGFloat width, height;
    if (self.usesResidentDisplay) {
        ReadyLinuxInputWindow *target = _inputWindows.lastObject;
        if (!_guestFocused || !target) return NO;
        width = target.window.width;
        height = target.window.height;
        if (NSIsEmptyRect(bounds) || !NSPointInRect(point, bounds)) return NO;
        // Direct Display stretches the game image to its entire viewport.
        // Map each axis from the AppKit proxy in the same way.
        location->x = (point.x - NSMinX(bounds)) * width / NSWidth(bounds);
        location->y = (NSMaxY(bounds) - point.y) * height / NSHeight(bounds);
        return location->y < height;
    } else if (_gameLayer && !_gameLayer.hidden) {
        width = _gameLayer.drawableSize.width;
        height = _gameLayer.drawableSize.height;
        if (width <= 0 || height <= 0) return NO;
    } else {
        CGImageRef image = (__bridge CGImageRef)self.layer.contents;
        if (!image) return NO;
        width = CGImageGetWidth(image);
        height = CGImageGetHeight(image);
    }
    CGFloat scale = MIN(NSWidth(bounds) / width, NSHeight(bounds) / height);
    if (scale <= 0) return NO;
    location->x = (point.x - (NSMidX(bounds) - width * scale / 2)) / scale;
    location->y = ((NSMidY(bounds) + height * scale / 2) - point.y) / scale;
    return location->x >= 0 && location->y >= 0 && location->x < width && location->y < height;
}

- (void)mouseMoved:(NSEvent *)event {
    ReadyLinuxDisplayPeer *peer = _activePeer;
    if (_relativeActive && peer) {
        // The detached pointer still reports the mouse's deltas, in points with the Mac's
        // acceleration; y grows downwards as in Windows. They go out in pixels of the window's
        // backing scale, as winemac.drv sends them in retina mode (WSD: every pixel quantity is
        // a pixel at the effective scale). wineobelisk.drv adds them up and moves by whole pixels.
        const CGFloat scale = self.window.backingScaleFactor ?: 1;
        Relative relative = {_activeWindow, 0, (float)(event.deltaX * scale), (float)(event.deltaY * scale),
                             eventTime(event)};
        if (relative.dx == 0 && relative.dy == 0) return;
        dispatch_async(_input, ^{ [peer send:relativeEvent data:&relative length:sizeof(relative)]; });
        return;
    }
    NSPoint point;
    if (![self pointForEvent:event point:&point]) return;
    _lastPointer = point;
    Motion motion = {_activeWindow, 0, point.x, point.y, eventTime(event)};
    dispatch_async(_input, ^{ [peer send:motionEvent data:&motion length:sizeof(motion)]; });
}
- (void)mouseDragged:(NSEvent *)event { [self mouseMoved:event]; }
- (void)rightMouseDragged:(NSEvent *)event { [self mouseMoved:event]; }
- (void)otherMouseDragged:(NSEvent *)event { [self mouseMoved:event]; }
- (void)sendButton:(NSEvent *)event down:(BOOL)down {
    if (!_activePeer || self.overlayVisible || !self.window.isKeyWindow) return;
    if (self.usesResidentDisplay && !_guestFocused) return;
    NSUInteger number = event.buttonNumber;
    NSPoint point = _lastPointer;
    BOOL inside = [self pointForEvent:event point:&point];
    // In relative mode the pointer stands still and wineobelisk.drv ignores the position.
    if (down && !inside && !_relativeActive) return;
    if (!down && ![_heldButtons containsIndex:number]) return;
    if (inside) _lastPointer = point;
    if (down) [_heldButtons addIndex:number];
    else [_heldButtons removeIndex:number];
    if (down && self.window.firstResponder != self) [self.window makeFirstResponder:self];
    Button button = {_activeWindow, (uint32_t)number, down,
                     (uint32_t)((event.modifierFlags >> 16) & 255), _lastPointer.x, _lastPointer.y,
                     eventTime(event)};
    ReadyLinuxDisplayPeer *peer = _activePeer;
    dispatch_async(_input, ^{ [peer send:buttonEvent data:&button length:sizeof(button)]; });
}
- (void)mouseDown:(NSEvent *)event { [self sendButton:event down:YES]; }
- (void)mouseUp:(NSEvent *)event { [self sendButton:event down:NO]; }
- (void)rightMouseDown:(NSEvent *)event { [self sendButton:event down:YES]; }
- (void)rightMouseUp:(NSEvent *)event { [self sendButton:event down:NO]; }
- (void)otherMouseDown:(NSEvent *)event { [self sendButton:event down:YES]; }
- (void)otherMouseUp:(NSEvent *)event { [self sendButton:event down:NO]; }
- (void)scrollWheel:(NSEvent *)event {
    NSPoint point;
    if (!(_relativeActive && _activePeer) && ![self pointForEvent:event point:&point]) return;
    Motion scroll = {_activeWindow, event.hasPreciseScrollingDeltas, event.scrollingDeltaX,
                     event.scrollingDeltaY, eventTime(event)};
    ReadyLinuxDisplayPeer *peer = _activePeer;
    dispatch_async(_input, ^{ [peer send:wheelEvent data:&scroll length:sizeof(scroll)]; });
}

- (void)sendKey:(NSEvent *)event down:(BOOL)down {
    ReadyLinuxDisplayPeer *peer = _activePeer;
    if (!peer || !self.window.isKeyWindow || self.overlayVisible ||
        (event.modifierFlags & NSEventModifierFlagCommand)) return;
    if (self.usesResidentDisplay && !_guestFocused) return;
    if (down) [_heldKeys addIndex:event.keyCode];
    else [_heldKeys removeIndex:event.keyCode];
    KeyMessage message = {.key = {_activeWindow, (down ? 1u : 0u) | (event.isARepeat ? 2u : 0u), event.keyCode,
                                  (uint32_t)((event.modifierFlags >> 16) & 255), eventTime(event)}};
    // The characters go along only when all of them fit in 32 bytes of UTF-8, as before.
    NSString *characters = event.characters;
    NSUInteger used = 0;
    NSRange rest = {0, 0};
    if (characters.length &&
        (![characters getBytes:message.text maxLength:sizeof(message.text) usedLength:&used
                      encoding:NSUTF8StringEncoding options:0 range:NSMakeRange(0, characters.length)
                remainingRange:&rest] || rest.length)) used = 0;
    const size_t length = sizeof(message.key) + used;
    dispatch_async(_input, ^{ [peer send:keyEvent data:&message length:length]; });
}
- (void)keyDown:(NSEvent *)event { [self sendKey:event down:YES]; }
- (void)keyUp:(NSEvent *)event { [self sendKey:event down:NO]; }

- (void)stop {
    [self removeWindowObservers];
    self.frameAccepted = nil;
    self.frameDisplayed = nil;
    self.renderedFrameUnconfirmed = nil;
    self.audioClock = nil;
    [_clock invalidate];
    _clock = nil;
    [_gameLayer removeFromSuperlayer];
    NSSet<ReadyLinuxDisplayPeer *> *peers;
    @synchronized (self) {
        if (_stopped) return;
        _stopped = YES;
#if DEBUG
        if (_clientFrames && !self.usesResidentDisplay)
            fprintf(stderr, "READY_LINUX_VIEW offered=%u layer_updates=%u metal=%u shown=%u\n",
                    _clientFrames, _layerUpdates, _gpuFrames, _shownFrames);
        if (_measurements >= 2) {
            const unsigned n = _measurements;
            qsort(_shownTime, n, sizeof(uint64_t), readyLinuxCompareTimes);
            for (unsigned i = 0; i + 1 < n; ++i) _shownTime[i] = _shownTime[i + 1] - _shownTime[i];
            qsort(_shownTime, n - 1, sizeof(uint64_t), readyLinuxCompareTimes);
            qsort(_toDisplay, n, sizeof(uint64_t), readyLinuxCompareTimes);
            qsort(_toEncode, n, sizeof(uint64_t), readyLinuxCompareTimes);
            qsort(_fromEncode, n, sizeof(uint64_t), readyLinuxCompareTimes);
            fprintf(stderr, "READY_LINUX_VIEW_TIMING shown=%u interval_p50_us=%llu interval_p90_us=%llu "
                            "receive_to_present_p50_us=%llu receive_to_present_p90_us=%llu "
                            "receive_to_encode_p50_us=%llu encode_to_present_p50_us=%llu\n", n,
                    _shownTime[(n - 2) / 2] / 1000, _shownTime[((n - 1) * 9 - 1) / 10] / 1000,
                    _toDisplay[(n - 1) / 2] / 1000, _toDisplay[(n * 9 - 1) / 10] / 1000,
                    _toEncode[(n - 1) / 2] / 1000, _fromEncode[(n - 1) / 2] / 1000);
        }
#endif
        peers = [_peers copy];
        [_peers removeAllObjects];
        _latestFrame = nil;
        _latestPeer = nil;
        _pendingMetal = nil;
    }
    if (_listener) dispatch_source_cancel(_listener);
    for (ReadyLinuxDisplayPeer *peer in peers) [peer stop];
    [_inputWindows removeAllObjects];
    _activePeer = nil;
    self.layer.contents = nil;
    [self updateRelativeMouse];
}

- (void)dealloc {
    [self removeWindowObservers];
    if (_relativeActive) {
        ReadyMousePointerAttach();
        [NSCursor unhide];
    }
    if (_listener) dispatch_source_cancel(_listener);
    for (ReadyLinuxDisplayPeer *peer in _peers) [peer stop];
}
@end
