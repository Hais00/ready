// SPDX-License-Identifier: GPL-3.0-only
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import "ReadyHostedView.h"
#include <mach-o/dyld.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include "Benchmark.h"

void beginBenchmark(RHGHostRef host, int socket, int rows);
bool checkBenchmarkSurface(IOSurfaceRef surface, bool compressed, unsigned frame);
bool reportBenchmark(const char *path);
static int benchmarkHeight, timing[2];

static unsigned samples, maxDelta;
#ifdef RHG_METALBENCH_SHA
#include "../MetalBench/Glass.h"
#endif

// Fixture-only verification on the host's actual destination after render
// completion and before presentation. Never compiled into the app.
bool RHGTestSurfacePixel(IOSurfaceRef surface, bool compressed) {
#ifdef RHG_METALBENCH_SHA
  return compressed == glassCompressed && glassSample(surface);
#else
  if (benchmarkHeight) {
    if (!checkBenchmarkSurface(surface, compressed, samples)) return false;
    ++samples;
    return true;
  }
  if (!surface || IOSurfaceGetWidth(surface) != 640 || IOSurfaceGetHeight(surface) != 360 ||
      IOSurfaceGetPlaneCount(surface) || IOSurfaceGetBytesPerElement(surface) != 4 ||
      IOSurfaceGetBytesPerRow(surface) < 640 * 4 ||
      IOSurfaceGetBytesPerRow(surface) > IOSurfaceGetAllocSize(surface) / 360 ||
      IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return false;
  const uint8_t *base = IOSurfaceGetBaseAddress(surface);
  uint8_t pixel[4] = {0}, expected[] = {32, 64, samples % 2 ? 192 : 128, 255};
  if (base) memcpy(pixel, base + 180 * IOSurfaceGetBytesPerRow(surface) + 320 * 4, sizeof pixel);
  if (IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess || !base) return false;
  for (int i = 0; i < 4; ++i) maxDelta = MAX(maxDelta, (unsigned)abs(pixel[i] - expected[i]));
  if (samples < 2 || maxDelta > (compressed ? 4 : 0)) {
    fprintf(stderr, "hostSample=%u bgra=%u,%u,%u,%u maxDelta=%u\n",
            samples, pixel[0], pixel[1], pixel[2], pixel[3], maxDelta);
  }
  ++samples;
  return pixel[3] == 255 && maxDelta <= (compressed ? 4 : 0);
#endif
}

static void firstFrame(void *context) { *(BOOL *)context = YES; }

// The caller has already consumed the renderer's startup receipt. Do not
// read from this channel or pass it to any process other than our fixture.
static BOOL inheritedChannel(void) {
  struct sockaddr_un peer = {0};
  int type = 0;
  socklen_t addressLength = sizeof(peer), typeLength = sizeof(type);
  return getpeername(3, (struct sockaddr *)&peer, &addressLength) == 0 &&
    peer.sun_family == AF_UNIX && !peer.sun_path[0] &&
    getsockopt(3, SOL_SOCKET, SO_TYPE, &type, &typeLength) == 0 && type == SOCK_STREAM;
}

static pid_t spawnGuest(NSString *directory, NSString *guest, RHGHostRef host, const char *mode) {
  BOOL simulated = !strcmp(mode, "--mock-display");
  BOOL screen = !strcmp(mode, "--display");
  BOOL external = !strcmp(mode, "--mock-constants") || screen || simulated || !strcmp(mode, "--pyrowave") || !strcmp(mode, "--external"), remote = !strcmp(mode, "--remote");
  NSString *library = [directory stringByAppendingPathComponent:@"libReadyHostedGame.dylib"];
  NSMutableArray<NSString *> *env = [@[
    [@"DYLD_INSERT_LIBRARIES=" stringByAppendingString:library],
    [@"READY_HOSTED_GAME_SERVICE=" stringByAppendingString:@(RHGHostService(host))],
    [@"READY_HOSTED_GAME_NONCE=" stringByAppendingString:@(RHGHostNonce(host))],
    [NSString stringWithFormat:@"TMPDIR=%@/tmp/", directory],
    [NSString stringWithFormat:@"HOME=%@/home", directory],
    [NSString stringWithFormat:@"CFFIXED_USER_HOME=%@/home", directory]
  ] mutableCopy];
  if (remote) [env addObject:@"READY_HOSTED_GAME_TRANSPORT=remote-layer"];
  if (external) [env addObject:@"READY_NATIVE_GPU_FD=3"];
  else [env addObject:@"READY_NATIVE_APPLE_METAL=1"];
  if (simulated || screen) [env addObject:@"READY_NATIVE_GPU_DISPLAY=1"];
  if (screen) [env addObject:[NSString stringWithFormat:@"READY_NATIVE_BENCH_REGISTRY=%llu", benchDisplayRegistry()]];
  if (benchmarkHeight) [env addObject:[NSString stringWithFormat:@"READY_NATIVE_BENCH=%d", benchmarkHeight]];
  char *args[] = {(char *)guest.fileSystemRepresentation, (char *)mode, NULL};
  char *environment[12] = {0};
  for (NSUInteger i = 0; i < env.count; ++i) environment[i] = (char *)env[i].UTF8String;
  posix_spawnattr_t attributes;
  posix_spawn_file_actions_t files;
  if (posix_spawnattr_init(&attributes) || posix_spawn_file_actions_init(&files)) return -1;
  pid_t pid = -1;
  int failure = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT) ||
    posix_spawn_file_actions_addinherit_np(&files, STDOUT_FILENO) ||
    posix_spawn_file_actions_addinherit_np(&files, STDERR_FILENO) ||
    (external && posix_spawn_file_actions_addinherit_np(&files, 3)) ||
    (benchmarkHeight && posix_spawn_file_actions_adddup2(&files, timing[1], BenchFD)) ||
    posix_spawn(&pid, args[0], &files, &attributes, args, environment);
  posix_spawn_file_actions_destroy(&files);
  posix_spawnattr_destroy(&attributes);
  if (external) close(3);
  if (benchmarkHeight) close(timing[1]);
  return failure ? -1 : pid;
}

int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc != 2) return 64;
#ifdef RHG_METALBENCH_SHA
    glassCompressed = !strcmp(argv[1], "--pyrowave");
    if ((!glassCompressed && strcmp(argv[1], "--external")) || getenv("READY_NATIVE_BENCH")) return 64;
#endif
    BOOL simulated = !strcmp(argv[1], "--mock-display");
    BOOL pyrowave = !strcmp(argv[1], "--pyrowave");
    BOOL screen = !strcmp(argv[1], "--display");
    uint64_t registry = screen ? benchDisplayRegistry() : 0;
    if (screen && (!registry || !getenv("READY_NATIVE_BENCH"))) {
      fprintf(stderr, "--display requires READY_NATIVE_BENCH=720 or 1080 and a decimal READY_NATIVE_BENCH_REGISTRY\n");
      return 64;
    }
    BOOL constants = !strcmp(argv[1], "--mock-constants");
    BOOL external = constants || screen || simulated || pyrowave || !strcmp(argv[1], "--external"), remote = !strcmp(argv[1], "--remote");
    if (!remote && !external && strcmp(argv[1], "--surface")) return 64;
    if (external && !inheritedChannel()) { fprintf(stderr, "Expected an anonymous renderer socket on fd 3\n"); return 65; }
    const char *bench = getenv("READY_NATIVE_BENCH");
    if (bench) {
      if (constants || simulated || remote || (strcmp(bench, "720") && strcmp(bench, "1080"))) return 64;
      benchmarkHeight = atoi(bench);
      if (socketpair(AF_UNIX, SOCK_STREAM, 0, timing)) return 74;
      // The fixture reads these timing records after guest termination.
      // Keep stress runs larger than one default socket buffer from blocking.
      int size = (int)(sizeof(BenchTimes) * BenchTotal + 4096);
      if (setsockopt(timing[1], SOL_SOCKET, SO_SNDBUF, &size, sizeof size) ||
          setsockopt(timing[0], SOL_SOCKET, SO_RCVBUF, &size, sizeof size)) return 74;
      int on = 1;
      if (setsockopt(timing[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on)) return 74;
    }
    char path[PATH_MAX], resolved[PATH_MAX];
    uint32_t length = sizeof(path);
    if (_NSGetExecutablePath(path, &length) || !realpath(path, resolved)) return 66;
    NSString *directory = [@(resolved) stringByDeletingLastPathComponent];
    if ([directory containsString:@":"]) return 66;
#ifdef RHG_METALBENCH_SHA
    NSString *guest = glassGuest(directory);
    if (!guest) return 66;
#else
    NSString *guest = [directory stringByAppendingPathComponent:@"Guest"];
#endif
    NSString *log = [directory stringByAppendingPathComponent:[NSUUID.UUID.UUIDString stringByAppendingString:@".jsonl"]];
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
    // No ordering, display capture, fullscreen request or input ownership.
    NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(20,80,320,180)
      styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
    uint64_t expectedRegistry = remote ? MTLCreateSystemDefaultDevice().registryID : 0;
    RHGHostRef host = remote
      ? RHGHostCreateRemote((__bridge void *)window, expectedRegistry,
                            guest.fileSystemRepresentation, log.fileSystemRepresentation)
      : RHGHostCreate((__bridge void *)window, false, guest.fileSystemRepresentation, log.fileSystemRepresentation);
    if (!host) return 67;
    if (remote && !RHGHostRequireMetalDevice(host, expectedRegistry)) { RHGHostDestroy(host); return 71; }
    if (!remote && !RHGHostEnableExternalMetal(host)) { RHGHostDestroy(host); return 70; }
    if (pyrowave && !RHGHostEnableNativePyrowave(host)) { RHGHostDestroy(host); return 73; }
    if ((screen || simulated) && !RHGHostEnableNativeDisplay(host, screen ? registry : UINT64_MAX - 1)) { RHGHostDestroy(host); return 72; }
    [window.contentView addSubview:(__bridge NSView *)RHGHostGetView(host)];
    RHGHostResize(host);
    BOOL first = NO, bound = NO;
    RHGHostSetFirstFrameCallback(host, &first, firstFrame);
    [window displayIfNeeded];
    if (benchmarkHeight && !screen) beginBenchmark(host, timing[0], benchmarkHeight);
    pid_t pid = spawnGuest(directory, guest, host, argv[1]);
    if (pid <= 0) { RHGHostDestroy(host); return 68; }
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:(external || benchmarkHeight) ? 120 : 15];
    int status = 0;
    for (;;) {
      pid_t result = waitpid(pid, &status, WNOHANG);
      if (result == pid) break;
      if (result == -1 && errno != EINTR) return 69;
      if (deadline.timeIntervalSinceNow <= 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        break;
      }
      [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.01]];
      bound |= RHGHostGuestPID(host) == pid;
#ifdef RHG_METALBENCH_SHA
      if (bound && RHGHostSurfacePresentCount(host)>=glassTarget) glassFinish(pid, guest);
#endif
    }
    // A constants-only guest can finish before the first run-loop tick.
    if (constants) bound |= RHGHostGuestPID(host) == pid;
    RHGHostStop(host);
    // Diagnostics are written asynchronously. Read the actual host counter
    // on its owning queue before releasing the host, never the guest's output.
    uint64_t frames = RHGHostSurfacePresentCount(host);
    uint64_t display = RHGHostNativeDisplayPresentCount(host);
    BOOL measured = !benchmarkHeight;
    if (screen) {
      // Timing comes from the guest after the renderer and RHG both
      // acknowledged the command. The independent count belongs to RHG.
      DisplayTiming result = {0};
      measured = recv(timing[0], &result, sizeof result, MSG_WAITALL) == sizeof result &&
        result.registry == registry && result.acknowledgements == display &&
        display > 1 && result.last > result.first && result.last - result.first >= 2400000000ULL;
      if (measured) {
        double seconds = (result.last - result.first) / 1.e9;
        printf("RHG_DISPLAY size=%dx%d registry=%llu seconds=%.6f guestAcks=%llu ackPerSecond=%.2f physicalFlips=unmeasured\n",
               benchmarkHeight * 16/9, benchmarkHeight, registry, seconds, result.acknowledgements, (display - 1) / seconds);
      }
    } else if (benchmarkHeight) {
      measured = reportBenchmark(argv[1]);
    }
    if (benchmarkHeight) close(timing[0]);
    RHGHostDestroy(host);
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    printf("guestStatus=%d bound=%d firstFrame=%d visible=%d hostPresents=%s log=%s\n", code, bound, first,
           window.visible, remote ? "remote-layer" : @(frames).stringValue.UTF8String, log.lastPathComponent.UTF8String);
#ifdef RHG_METALBENCH_SHA
    glassPrintRate();
    printf("glassFrames=%u unique=%u accessory=%d guestWindow=%d\n",
           samples, glassUnique, glassAccessory, glassIndependentWindow);
    return code || !bound || !first || window.visible || display || samples != frames ||
      samples < glassTarget || glassUnique < 10 || !glassClosing || !glassAccessory || glassIndependentWindow;
#endif
    if (screen) printf("displayPresents=%llu\n", display);
    if (simulated) printf("mockDisplayPresents=%llu\n", display);
    if (constants) return code || !bound || first || window.visible || frames || display || samples;
    if (!remote && !simulated && !benchmarkHeight) printf("hostSamples=%u maxDelta=%u\n", samples, maxDelta);
    unsigned expected = remote || simulated || screen ? 0 : benchmarkHeight ? BenchTotal : 42;
    return code || !measured || !bound || !first || window.visible || samples != frames || frames != expected ||
      (!screen && display != (simulated ? 42 : 0));
  }
}
