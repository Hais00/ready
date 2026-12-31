// SPDX-License-Identifier: GPL-3.0-only
// Compile only into the development host created by the MetalBench build.
// The regular synthetic guest and the shipping launcher never include this file.
#import <CommonCrypto/CommonDigest.h>
#include <time.h>

static NSString *glassGuest(NSString *directory) {
    NSString *bundle = [directory stringByAppendingPathComponent:@"MetalBench.app"];
    NSBundle *app = [NSBundle bundleWithPath:bundle];
    NSString *path = [bundle stringByAppendingPathComponent:@"Contents/MacOS/MetalBench"];
    if (![app.bundleIdentifier isEqualToString:@"app.ready.test.MetalBench"] ||
        ![app.executablePath isEqualToString:path] ||
        ![path.stringByResolvingSymlinksInPath isEqualToString:path]) return nil;
    NSData *image = [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nil];
    if (!image.length || image.length > UINT32_MAX) return nil;
    unsigned char hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(image.bytes, (CC_LONG)image.length, hash);
    NSMutableString *digest = [NSMutableString string];
    for (unsigned i=0; i<sizeof hash; i++) [digest appendFormat:@"%02x", hash[i]];
    return [digest isEqualToString:@RHG_METALBENCH_SHA] ? path : nil;
}

enum { glassTarget = 16 };
static uint64_t glassHashes[glassTarget];
static unsigned glassUnique;
static BOOL glassClosing, glassAccessory, glassIndependentWindow, glassCompressed;
static uint64_t glassBegan, glassLast;
static unsigned glassMeasured;

// The integrated preview changes ray count to approach its own time budget.
// This measures deliveries at the offscreen host, never physical display FPS.
static BOOL glassTimed(void) {
    const char *value=getenv("READY_TEST_METALBENCH_TIMING");
    return value && !strcmp(value,"1");
}
static BOOL glassReadyToFinish(void) {
    if (!glassTimed()) return YES;
    return glassBegan && glassLast-glassBegan >= 6000000000ULL;
}
static void glassPrintRate(void) {
    if (glassMeasured && glassLast>glassBegan) {
        double seconds=(double)(glassLast-glassBegan)*1e-9;
        printf("transport=%s intervals=%u seconds=%.6f hostDeliveriesPerSecond=%.3f\n",
               glassCompressed?"PyroWave":"framebuffer",glassMeasured,seconds,glassMeasured/seconds);
    }
}

static bool glassSample(IOSurfaceRef surface) {
    if (!surface || IOSurfaceGetWidth(surface)!=1280 || IOSurfaceGetHeight(surface)!=720 ||
        IOSurfaceGetPlaneCount(surface) || IOSurfaceGetBytesPerElement(surface)!=4) return false;
    size_t pitch=IOSurfaceGetBytesPerRow(surface);
    if (pitch < 1280*4 || pitch > IOSurfaceGetAllocSize(surface)/720 ||
        IOSurfaceLock(surface,kIOSurfaceLockReadOnly,NULL)!=kIOReturnSuccess) return false;
    const uint8_t *base=IOSurfaceGetBaseAddress(surface);
    uint8_t low=255, high=0;
    BOOL opaque=YES;
    uint64_t hash=14695981039346656037ULL;
    // 20 x 16 points, sampled at the destination, after the renderer returned.
    if (base) for (unsigned row=15; row<720; row+=45) {
        for (unsigned col=10; col<1280; col+=65) {
            const uint8_t *p=base+pitch*row+4*col;
            opaque &= p[3]==255;
            for (unsigned channel=0; channel<3; channel++) {
                low=MIN(low,p[channel]); high=MAX(high,p[channel]);
                hash=(hash^p[channel])*1099511628211ULL;
            }
        }
    }
    if (IOSurfaceUnlock(surface,kIOSurfaceLockReadOnly,NULL)!=kIOReturnSuccess ||
        !base || !opaque || high<=low+30) return false;
    if (glassUnique<glassTarget) {
        unsigned i=0;
        while (i<glassUnique && glassHashes[i]!=hash) i++;
        if (i==glassUnique) glassHashes[glassUnique++]=hash;
    }
    samples++;
    if (glassTimed() && samples>=glassTarget && !glassReadyToFinish()) {
        uint64_t now=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (!glassBegan) glassBegan=now;
        else glassMeasured++;
        glassLast=now;
    }
    return true;
}

static void glassFinish(pid_t pid, NSString *guest) {
    if (glassClosing || !glassReadyToFinish()) return;
    NSRunningApplication *app=[NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    if (![app.bundleIdentifier isEqualToString:@"app.ready.test.MetalBench"] ||
        ![app.executableURL.path isEqualToString:guest]) return;
    glassAccessory=app.activationPolicy==NSApplicationActivationPolicyAccessory;
    NSArray *windows=CFBridgingRelease(CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly|kCGWindowListExcludeDesktopElements,kCGNullWindowID));
    glassIndependentWindow=windows==nil;
    for (NSDictionary *window in windows) {
        if ([window[(__bridge id)kCGWindowOwnerPID] intValue]==pid) glassIndependentWindow=YES;
    }
    glassClosing=[app terminate];
}
