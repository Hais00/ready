// SPDX-License-Identifier: GPL-3.0-only
// The renderer in the process of a hosted game, from launch to exit, on this Mac's
// GPU: the injected library, its constructor, the environment, drawables of the host
// and both returns to its window. test_local_hosted.sh builds two programs of this
// file. The guest stands for a game: hardened, with a game's two entitlements, linked
// to nothing of Ready's. The host stands for Ready: hidden, it checks every picture
// where it would be shown.
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <crt_externs.h>
#include <mach-o/dyld.h>
#include <servers/bootstrap.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <sys/wait.h>

enum { kFrames = 42, kResized = 21 };
static const CGSize kSizes[2] = {{640, 360}, {848, 480}};
static uint8_t red(unsigned frame) { return frame % 2 ? 192 : 128; }

#ifdef LOCAL_GUEST
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "guest:%d: %s\n", __LINE__, #x); fflush(NULL); _exit(3); } } while (0)

static BOOL ours(id<MTLDevice> device) { return [NSStringFromClass([device class]) isEqual:@"RNVDevice"]; }
static _Atomic unsigned early;
@interface EarlyBird : NSObject
@end
@implementation EarlyBird
// The first code of a game that can run. It finds the device and none of the names.
+ (void)load {
    @autoreleasepool {
        CHECK(ours(MTLCreateSystemDefaultDevice()) && !getenv("READY_NATIVE_LOCAL"));
        atomic_fetch_add(&early, 1);
    }
}
@end
__attribute__((constructor)) static void enumerate(void) {
    @autoreleasepool {
        NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
        CHECK(devices.count == 1 && ours(devices.firstObject));
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = devices.firstObject;
        CHECK(layer.device == devices.firstObject);
        atomic_fetch_add(&early, 1);
    }
}

static BOOL foreign(const char *entry) {
    static const char *const names[] = {"READY_", "RHG_", "MESA_", "DYLD_INSERT_LIBRARIES"};
    if (!strncmp(entry, "READY_STEAM_", 12)) return NO;     // See findSteam.
    for (unsigned i = 0; i < 4; ++i)
        if (!strncmp(entry, names[i], strlen(names[i]))) return YES;
    return NO;
}
// Steam's library looks for its client when the game first turns to it, long after
// the start. The adapter inserted for that asks for the name to use only then.
static void findSteam(void) {
    const char *name = getenv("READY_STEAM_DISCOVERY_SERVICE");
    mach_port_t client = MACH_PORT_NULL, found = MACH_PORT_NULL;
    CHECK(name);
    CHECK(!bootstrap_check_in(bootstrap_port, name, &client));
    CHECK(!bootstrap_look_up(bootstrap_port, "com.valvesoftware.steam.ipctool", &found) && found == client);
}
// What Ready said to this process, a program started from it does not hear.
static void childEnvironment(char **environment) {
    for (char **entry = environment; *entry; ++entry) CHECK(!foreign(*entry));
    for (char **entry = *_NSGetEnviron(); *entry; ++entry) CHECK(!foreign(*entry));
    CHECK(getenv("LOCAL_KEEPS") && !strcmp(getenv("LOCAL_KEEPS"), "1"));
    int output[2];
    CHECK(!pipe(output));
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, output[1], 1);
    char *arguments[] = {"/usr/bin/env", NULL};
    pid_t child;
    CHECK(!posix_spawn(&child, arguments[0], &actions, NULL, arguments, environment));
    close(output[1]);
    FILE *lines = fdopen(output[0], "r");
    char line[4096];
    while (fgets(line, sizeof line, lines)) CHECK(!foreign(line));
    fclose(lines);
    int status;
    CHECK(waitpid(child, &status, 0) == child && !status);
}

static _Atomic bool leaving;
static void churn(id<MTLDevice> device, unsigned seed) {
    // Objects come and go on another thread while the frames are drawn, and until
    // the process is gone.
    for (;;) @autoreleasepool {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:16 + seed % 64 height:16 mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead;
        d.storageMode = MTLStorageModePrivate;
        id<MTLTexture> texture = [device newTextureWithDescriptor:d];
        id<MTLBuffer> buffer = [device newBufferWithLength:256 + seed % 9000 options:MTLResourceStorageModeShared];
        if (!texture || !buffer.contents) {
            CHECK(atomic_load(&leaving));   // Only the end takes the device away.
            return;
        }
        memset(buffer.contents, (int)seed, buffer.length);
        seed = seed * 1103515245 + 12345;
    }
}

// One picture on the layer, in the colour the host expects of it.
static id<MTLCommandBuffer> draw(CAMetalLayer *layer, id<MTLCommandQueue> queue, id<MTLBuffer> samples, unsigned frame) {
    const CGSize size = kSizes[frame >= kResized];
    layer.drawableSize = size;
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    CHECK(drawable && drawable.texture.device == layer.device && drawable.texture.width == size.width);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(red(frame) / 255., 64. / 255., 32. / 255., 1);
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
    if (samples) {
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromTexture:drawable.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(300, 170, 0)
                   sourceSize:MTLSizeMake(1, 1, 1) toBuffer:samples destinationOffset:256 * frame
            destinationBytesPerRow:256 destinationBytesPerImage:256];
        [blit endEncoding];
    }
    [commands presentDrawable:drawable];
    [commands commit];
    return commands;
}

int main(int argc, char **argv, char **environment) {
    @autoreleasepool {
        CHECK(argc == 2 && atomic_load(&early) == 2);
        childEnvironment(environment);
        findSteam();
        const char *ending = argv[1];
        [NSApplication sharedApplication];
        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 320, 180)
            styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        [window orderFront:nil];
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        CHECK(ours(device));
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = device;
        layer.frame = CGRectMake(0, 0, 320, 180);
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> samples = [device newBufferWithLength:256 * kFrames options:MTLResourceStorageModeShared];
        CHECK(queue && samples.contents);
        for (unsigned i = 0; i < 3; ++i)
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ churn(device, i * 7919 + 1); });
        id<MTLCommandBuffer> last = nil;
        for (unsigned frame = 0; frame < kFrames; ++frame) @autoreleasepool { last = draw(layer, queue, samples, frame); }
        [last waitUntilCompleted];
        CHECK(last.status == MTLCommandBufferStatusCompleted && !last.error);
        for (unsigned frame = 0; frame < kFrames; ++frame) {
            const uint8_t *pixel = (const uint8_t *)samples.contents + 256 * frame, expected[] = {32, 64, red(frame), 255};
            CHECK(!memcmp(pixel, expected, 4));
        }
        [CATransaction flush];
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.3]];
        fprintf(stderr, "guest: %d frames verified, ending with %s\n", kFrames, ending);
        // The end of a game: threads that still create, work that nobody waits for.
        id<MTLBuffer> large = [device newBufferWithLength:64 << 20 options:MTLResourceStorageModePrivate];
        for (unsigned i = 0; i < 24; ++i) {
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
            [blit fillBuffer:large range:NSMakeRange(0, large.length) value:(uint8_t)i];
            [blit endEncoding];
            [commands addCompletedHandler:^(id<MTLCommandBuffer> done) {
                // No command buffer fails because the process ends.
                if (done.error) _exit(5);
            }];
            [commands commit];
        }
        atomic_store(&leaving, true);
        if (!strcmp(ending, "exit")) exit(0);
        if (!strcmp(ending, "_exit")) _exit(0);
        if (!strcmp(ending, "kill")) kill(getpid(), SIGKILL);
        if (!strcmp(ending, "abort")) abort();
        if (!strcmp(ending, "fork")) {
            // A child inherits the exit handlers, but neither the card nor the
            // threads. It must end at once and leave this process its session.
            const pid_t child = fork();
            if (!child) {
                alarm(10);
                exit(0);
            }
            int status;
            CHECK(child > 0 && waitpid(child, &status, 0) == child && !status);
            id<MTLCommandBuffer> after = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [after blitCommandEncoder];
            [blit fillBuffer:samples range:NSMakeRange(0, 256) value:0xa5];
            [blit endEncoding];
            [after commit];
            [after waitUntilCompleted];
            CHECK(after.status == MTLCommandBufferStatusCompleted && *(const uint8_t *)samples.contents == 0xa5);
        }
        if (!strcmp(ending, "thread")) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ exit(0); });
            dispatch_semaphore_wait(dispatch_semaphore_create(0), DISPATCH_TIME_FOREVER);
        }
        if (!strcmp(ending, "play")) {
            // The thread that draws is told nothing: it plays on until it is gone.
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
                for (unsigned frame = kFrames;; ++frame) @autoreleasepool { draw(layer, queue, nil, frame); }
            });
            usleep(300000);
            exit(0);
        }
        return 0;   // "return": out of main, as an application ends that was told to.
    }
}
#else
#import "ReadyHostedView.h"
#import <IOSurface/IOSurface.h>

static unsigned pictures, maxDelta;
// Called by the host view on the surface it is about to show.
bool RHGTestSurfacePixel(IOSurfaceRef surface, bool compressed) {
    const CGSize size = kSizes[pictures >= kResized];
    if (!surface || IOSurfaceGetWidth(surface) != size.width || IOSurfaceGetHeight(surface) != size.height ||
        IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return false;
    const uint8_t *base = IOSurfaceGetBaseAddress(surface);
    const uint8_t expected[] = {32, 64, red(pictures), 255};
    unsigned worst = base ? 0 : 255;
    for (unsigned y = 5; base && y < size.height; y += 97)
        for (unsigned x = 7; x < size.width; x += 113)
            for (unsigned i = 0; i < 4; ++i)
                worst = MAX(worst, (unsigned)abs(base[y * IOSurfaceGetBytesPerRow(surface) + 4 * x + i] - expected[i]));
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    maxDelta = MAX(maxDelta, worst);
    ++pictures;
    return worst <= (compressed ? 4 : 0);
}
static void firstFrame(void *context) { *(BOOL *)context = YES; }

int main(int argc, char **argv) {
    @autoreleasepool {
        const BOOL pyrowave = argc == 4 && !strcmp(argv[3], "--pyrowave");
        if ((argc != 3 && !pyrowave) || !getenv("READY_TEST_APPLE_APP")) return 64;
        const char *library = argv[1], *ending = argv[2];
        char path[PATH_MAX], actual[PATH_MAX];
        uint32_t length = sizeof(path);
        if (_NSGetExecutablePath(path, &length) || !realpath(path, actual)) return 66;
        NSString *folder = [@(actual) stringByDeletingLastPathComponent];
        NSString *guest = [folder stringByAppendingPathComponent:@"LocalGuest"];
        NSString *log = [folder stringByAppendingPathComponent:[NSUUID.UUID.UUIDString stringByAppendingString:@".jsonl"]];
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(20, 80, 320, 180)
            styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        RHGHostRef host = RHGHostCreate((__bridge void *)window, false, guest.fileSystemRepresentation,
                                        log.fileSystemRepresentation);
        if (!host || !RHGHostEnableExternalMetal(host) || (pyrowave && !RHGHostEnableNativePyrowave(host))) return 67;
        [window.contentView addSubview:(__bridge NSView *)RHGHostGetView(host)];
        RHGHostResize(host);
        BOOL first = NO, bound = NO;
        RHGHostSetFirstFrameCallback(host, &first, firstFrame);
        [window displayIfNeeded];
        NSString *session = [NSUUID.UUID.UUIDString stringByReplacingOccurrencesOfString:@"-" withString:@""].lowercaseString;
        NSMutableArray<NSString *> *names = [@[
            // As a Steam game is started: its three adapters come first. They stand in
            // for the file and shared memory calls of the renderer and its driver too.
            [NSString stringWithFormat:@"DYLD_INSERT_LIBRARIES=%@/libSteamFiles.dylib:%@/libSteamIPC.dylib:"
                                        "%@/libSteamDiscovery.dylib:%@/libReadyHostedGame.dylib",
                                       folder, folder, folder, folder],
            [@"READY_STEAM_DISCOVERY_SERVICE=app.ready.steam.ipctool." stringByAppendingString:session],
            [@"READY_STEAM_IPC_NAMESPACE=" stringByAppendingString:session],
            [NSString stringWithFormat:@"READY_STEAM_ORIGINAL_STATE_ROOT=%@/steam", folder],
            [NSString stringWithFormat:@"READY_STEAM_PRIVATE_STATE_ROOT=%@/steam-private", folder],
            [@"READY_HOSTED_GAME_SERVICE=" stringByAppendingString:@(RHGHostService(host))],
            [@"READY_HOSTED_GAME_NONCE=" stringByAppendingString:@(RHGHostNonce(host))],
            [NSString stringWithFormat:@"TMPDIR=%@/tmp/", folder], [NSString stringWithFormat:@"HOME=%@/home", folder],
            [NSString stringWithFormat:@"CFFIXED_USER_HOME=%@/home", folder],
            @"READY_NATIVE_LOCAL=1", [@"READY_NATIVE_LOCAL_LIBRARY=" stringByAppendingString:@(library)],
            [@"READY_TEST_APPLE_APP=" stringByAppendingString:@(getenv("READY_TEST_APPLE_APP"))],
            @"MESA_SHADER_CACHE_DISABLE=true", @"RHG_INPUT_TRACE=0", @"LOCAL_KEEPS=1",
            @"VK_DRIVER_FILES=/dev/null", @"VK_ICD_FILENAMES=/dev/null"
        ] mutableCopy];
        if (pyrowave) [names addObject:@"READY_NATIVE_GPU_PYROWAVE=1"];
        for (NSString *name in @[@"READY_NATIVE_TWIN", @"READY_NATIVE_PROFILE_DIR"])
            if (getenv(name.UTF8String))
                [names addObject:[NSString stringWithFormat:@"%@=%s", name, getenv(name.UTF8String)]];
        char *environment[24] = {0};
        for (NSUInteger i = 0; i < names.count; ++i) environment[i] = (char *)names[i].UTF8String;
        char *arguments[] = {(char *)guest.fileSystemRepresentation, (char *)ending, NULL};
        pid_t pid = 0;
        if (posix_spawn(&pid, arguments[0], NULL, NULL, arguments, environment)) return 68;
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:60];
        int status = 0;
        BOOL late = NO;
        while (waitpid(pid, &status, WNOHANG) != pid) {
            if (!late && deadline.timeIntervalSinceNow <= 0) {
                late = YES;
                kill(pid, SIGKILL);
            }
            [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.01]];
            bound |= RHGHostGuestPID(host) == pid;
        }
        RHGHostStop(host);
        const uint64_t shown = RHGHostSurfacePresentCount(host);
        RHGHostDestroy(host);
        const int signal = !strcmp(ending, "kill") ? SIGKILL : !strcmp(ending, "abort") ? SIGABRT : 0;
        const BOOL ended = signal ? WIFSIGNALED(status) && WTERMSIG(status) == signal
                                  : WIFEXITED(status) && !WEXITSTATUS(status);
        // A game that plays on until its end shows more.
        const BOOL counted = !strcmp(ending, "play") ? pictures > kFrames && shown > kFrames
                                                     : pictures == kFrames && shown == kFrames;
        const BOOL ok = ended && !late && bound && first && !window.visible && counted;
        printf("%s %s: %s, status=%#x pictures=%u shown=%llu maxDelta=%u\n", pyrowave ? "pyrowave" : "framebuffer",
               ending, ok ? "passed" : "FAILED", status, pictures, shown, maxDelta);
        if (ok) [NSFileManager.defaultManager removeItemAtPath:log error:nil];
        return !ok;
    }
}
#endif
