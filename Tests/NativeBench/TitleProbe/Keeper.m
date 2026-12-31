// SPDX-License-Identifier: GPL-3.0-only
// Starts one title with the injected library, as Ready does, without Ready's window. It is the hidden host
// of the library's own protocol (Sources/ReadyHostedView): it receives the pictures, checks the number
// they carry and never shows anything. The environment it was given goes to the title.
//
//   title-keeper --shim LIBRARY --log FILE [--pyrowave] [--remote] [--limit SECONDS] -- PROGRAM [ARGUMENTS]
//
// The first line, `keeper title=PID host=PID`, is the session's own account of the process it started.
#import <Cocoa/Cocoa.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <sys/wait.h>
#include "Picture.h"
#import "ReadyHostedView.h"

static unsigned pictures, readable, distinct, backwards;
static int64_t latest = -1;

static int number(const uint8_t *base, size_t pitch, unsigned row) {
    unsigned value = 0;
    for (unsigned bit = 0; bit < PictureBits; ++bit)
        value |= (unsigned)(base[(row * PictureBlock + PictureBlock / 2) * pitch + (bit * PictureBlock + PictureBlock / 2) * 4 + 1] > 127) << bit;
    return (int)value;
}

// Called by the host's fixture hook on the picture it is about to present. It only counts: a title that
// draws something else is no error of the host.
bool RHGTestSurfacePixel(IOSurfaceRef surface, bool compressed) {
    (void)compressed;
    ++pictures;
    if (!surface || IOSurfaceGetWidth(surface) != PictureWidth || IOSurfaceGetHeight(surface) != PictureHeight ||
        IOSurfaceGetPlaneCount(surface) || IOSurfaceGetBytesPerElement(surface) != 4 ||
        IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return true;
    const uint8_t *base = IOSurfaceGetBaseAddress(surface);
    const size_t pitch = IOSurfaceGetBytesPerRow(surface);
    const int value = base ? number(base, pitch, 0) : 0, inverse = base ? number(base, pitch, 1) : 0;
    (void)IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    if (value != (~inverse & ((1 << PictureBits) - 1))) return true;
    ++readable;
    if (value > latest) ++distinct;
    else if (value < latest) ++backwards;
    latest = value;
    return true;
}

static void firstFrame(void *context) { *(BOOL *)context = YES; }

static pid_t start(NSString *shim, RHGHostRef host, BOOL remote, char **arguments) {
    NSMutableDictionary<NSString *, NSString *> *values = [NSProcessInfo.processInfo.environment mutableCopy];
    values[@"DYLD_INSERT_LIBRARIES"] = shim;
    values[@"READY_HOSTED_GAME_SERVICE"] = @(RHGHostService(host));
    values[@"READY_HOSTED_GAME_NONCE"] = @(RHGHostNonce(host));
    if (remote) values[@"READY_HOSTED_GAME_TRANSPORT"] = @"remote-layer";
    char **environment = calloc(values.count + 1, sizeof *environment);
    size_t used = 0;
    for (NSString *key in values)
        environment[used++] = strdup([NSString stringWithFormat:@"%@=%@", key, values[key]].UTF8String);
    posix_spawnattr_t attributes;
    posix_spawn_file_actions_t files;
    pid_t pid = -1;
    if (posix_spawnattr_init(&attributes) || posix_spawn_file_actions_init(&files)) return -1;
    // As ReadySessionHost does: no descriptor of this process but the two for its output.
    const int failure = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETPGROUP) ||
        posix_spawnattr_setpgroup(&attributes, 0) ||
        posix_spawn_file_actions_addopen(&files, STDIN_FILENO, "/dev/null", O_RDONLY, 0) ||
        posix_spawn_file_actions_addinherit_np(&files, STDOUT_FILENO) ||
        posix_spawn_file_actions_addinherit_np(&files, STDERR_FILENO) ||
        posix_spawn(&pid, arguments[0], &files, &attributes, arguments, environment);
    posix_spawn_file_actions_destroy(&files);
    posix_spawnattr_destroy(&attributes);
    for (size_t i = 0; i < used; ++i) free(environment[i]);
    free(environment);
    return failure ? -1 : pid;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        NSString *shim = nil, *log = nil;
        BOOL pyrowave = NO, remote = NO;
        double limit = 90;
        int program = 0;
        for (int i = 1; i < argc && !program; ++i) {
            if (!strcmp(argv[i], "--")) program = i + 1;
            else if (!strcmp(argv[i], "--pyrowave")) pyrowave = YES;
            else if (!strcmp(argv[i], "--remote")) remote = YES;
            else if (i + 1 >= argc) return 64;
            else if (!strcmp(argv[i], "--shim")) shim = @(argv[++i]);
            else if (!strcmp(argv[i], "--log")) log = @(argv[++i]);
            else if (!strcmp(argv[i], "--limit")) limit = atof(argv[++i]);
            else return 64;
        }
        if (!program || program >= argc || argv[program][0] != '/' || ![shim hasPrefix:@"/"] || ![log hasPrefix:@"/"] ||
            (pyrowave && remote) || limit <= 0) return 64;
        setvbuf(stdout, NULL, _IOLBF, 0);
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
        // Never ordered in: no picture of a title appears on the Mac.
        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(20, 80, PictureWidth / 2, PictureHeight / 2)
                                                       styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        const uint64_t registry = remote ? MTLCreateSystemDefaultDevice().registryID : 0;
        RHGHostRef host = remote ? RHGHostCreateRemote((__bridge void *)window, registry, argv[program], log.fileSystemRepresentation)
                                 : RHGHostCreate((__bridge void *)window, false, argv[program], log.fileSystemRepresentation);
        if (!host || (remote ? !RHGHostRequireMetalDevice(host, registry) : !RHGHostEnableExternalMetal(host)) ||
            (pyrowave && !RHGHostEnableNativePyrowave(host))) {
            fprintf(stderr, "keeper: the hidden host could not start\n");
            return 70;
        }
        [window.contentView addSubview:(__bridge NSView *)RHGHostGetView(host)];
        RHGHostResize(host);
        BOOL first = NO;
        RHGHostSetFirstFrameCallback(host, &first, firstFrame);
        [window displayIfNeeded];
        const pid_t pid = start(shim, host, remote, argv + program);
        if (pid <= 0) {
            fprintf(stderr, "keeper: the title did not start\n");
            RHGHostDestroy(host);
            return 71;
        }
        printf("keeper title=%d host=%d\n", pid, getpid());
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:limit];
        int status = 0;
        BOOL late = NO;
        int32_t bound = 0;
        for (;;) {
            const pid_t gone = waitpid(pid, &status, WNOHANG);
            if (gone == pid) break;
            if (gone < 0 && errno != EINTR) return 71;
            if (deadline.timeIntervalSinceNow <= 0) {
                late = YES;
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                break;
            }
            [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.01]];
            if (!bound) bound = RHGHostGuestPID(host);
        }
        if (!bound) bound = RHGHostGuestPID(host);
        RHGHostStop(host);
        const uint64_t presents = RHGHostSurfacePresentCount(host);
        RHGHostDestroy(host);
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        printf("keeper title=%d bound=%d status=%d late=%d first=%d presents=%llu pictures=%u readable=%u distinct=%u backwards=%u visible=%d\n",
               pid, bound, code, late, first, presents, pictures, readable, distinct, backwards, window.visible);
        return window.visible ? 72 : late ? 73 : code;
    }
}
