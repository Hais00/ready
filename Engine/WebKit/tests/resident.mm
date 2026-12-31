// SPDX-License-Identifier: GPL-3.0-only
// Local MSE, a real WebKit display list, and a CPU peer for the Ready protocol.
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>
#import "TestRoute.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

@interface WKWebView (ReadyResidentTest)
+ (void)readySetDisplayHDR:(BOOL)active;
+ (void)readySetVideoRoute:(uint64_t)route handler:(void (^)(uint64_t, NSData *, void (^)(NSData *)))handler;
- (void)readyDrawWidth:(NSInteger)width height:(NSInteger)height completionHandler:(void (^)(NSData *))completion;
@end

static constexpr NSInteger width = 320, height = 192;
#if READY_MOCK_RASTER
static constexpr uint32_t movieWidth = 320, movieHeight = 192;
#else
static constexpr uint32_t movieWidth = 3840, movieHeight = 2160;
#endif
static double now() { return NSProcessInfo.processInfo.systemUptime; }

static void require(bool ok, const char* message)
{
    if (!ok) {
        fprintf(stderr, "FAIL %s\n", message);
        exit(1);
    }
}

static void waitUntil(bool (^done)(), double seconds = 18.)
{
    double deadline = now() + seconds;
    while (!done() && now() < deadline) {
        @autoreleasepool {
            auto* event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate dateWithTimeIntervalSinceNow:.004]
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
            if (event) [NSApp sendEvent:event];
            [NSApp updateWindows];
        }
    }
    require(done(), "WebKit or renderer timed out");
}

static void pump(double seconds)
{
    double deadline = now() + seconds;
    waitUntil(^bool { return now() >= deadline; });
}

static NSDictionary* script(WKWebView* view, NSString* body, NSDictionary* args)
{
    __block bool done = false;
    __block NSDictionary* result = nil;
    [view callAsyncJavaScript:body arguments:args inFrame:nil inContentWorld:WKContentWorld.pageWorld
        completionHandler:^(id value, NSError* error) {
            if (error) NSLog(@"Script failed %@ %@", error, error.userInfo);
            if ([value isKindOfClass:NSDictionary.class]) result = value;
            done = true;
        }];
    waitUntil(^bool { return done; });
    require(result != nil, "No JavaScript result");
    NSData* json = [NSJSONSerialization dataWithJSONObject:result options:0 error:nil];
    printf("JS %s\n", [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding].UTF8String);
    return result;
}

struct Counts {
    unsigned requests{}, decoded{}, declined{}, released{}, releaseFailures{}, close{}, fallback{};
    unsigned read{}, readOK{}, draws{}, withToken{}, rendered{}, refused{}, noList{}, bitmap{};
    unsigned late{}, wrong{}, maxLeases{};
};

static NSData* movieToken(NSData* list, uint32_t& transfer, Counts& stats)
{
    if (!list.length) { ++stats.noList; return nil; }
    require(list.length <= (80u<<20), "Large display list");
    size_t offset = 0;
    NSData* token = nil;
    unsigned count = 0;
    while (offset < list.length) {
        uint32_t item[16];
        require(++count <= 65536 && list.length - offset >= sizeof(item), "Invalid draw header");
        [list getBytes:item range:NSMakeRange(offset, sizeof(item))];
        offset += sizeof(item);
        uint32_t w = item[11], h = item[12], type = item[14];
        require(type <= 13 && w < 65536 && h < 65536 && !item[15], "Unknown draw record");
        size_t bytes = type >= 4 ? 16 : size_t(w) * h * (type == 3 ? 8 : type ? 3 : 4);
        require(bytes <= list.length - offset, "Truncated draw data");
        if (type >= 4) {
            require(!token && w == movieWidth && h == movieHeight, "Unexpected resident dimensions or duplicate");
            transfer = type;
            token = [list subdataWithRange:NSMakeRange(offset, 16)];
        } else if (bytes && w >= 300 && h >= 160)
            ++stats.bitmap;
        offset += bytes;
    }
    return token;
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        setvbuf(stdout, nullptr, _IOLBF, 0);
        require(argc == 3 && (!strcmp(argv[2], "sdr") || !strcmp(argv[2], "pq")), "live clip.webm sdr|pq");
        bool hdr = !strcmp(argv[2], "pq");
        auto* data = [NSData dataWithContentsOfFile:@(argv[1])];
        require(data.length && data.length < 16 * 1024 * 1024, "Expected short local WebM");
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        require([WKWebView respondsToSelector:@selector(readySetVideoRoute:handler:)]
            && [WKWebView instancesRespondToSelector:@selector(readyDrawWidth:height:completionHandler:)], "Ready WebKit required");
        [WKWebView readySetDisplayHDR:hdr];
        auto* config = [WKWebViewConfiguration new];
        config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        config.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeNone;
        auto* view = [[WKWebView alloc] initWithFrame:NSMakeRect(0,0,width,height) configuration:config];
        auto* window = [[NSWindow alloc] initWithContentRect:view.bounds styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
        window.contentView = view;
        window.title = @"Ready · Resident frame probe";
        [window center];
        [window orderFrontRegardless];
        [view loadHTMLString:@"<!doctype html><title>Ready</title><body style='margin:0;background:#111'><video muted playsinline width=320 height=192 style='display:block'></video>"
                     baseURL:[NSURL URLWithString:@"https://ready.invalid/"]];
        waitUntil(^bool { return [view.title isEqualToString:@"Ready"] && !view.loading; });
        ReadyTestRoute* route = [ReadyTestRoute new];
        __block Counts stats;
        auto* issued = [NSMutableSet<NSData*> set];
        auto* active = [NSMutableSet<NSData*> set];
        auto* painted = [NSMutableSet<NSData*> set];
        __block bool canvasPhase = false;
        bool mp4 = [@(argv[1]) hasSuffix:@".mp4"];
        const uint32_t decodeOp = (hdr ? 11 : 8) + (mp4 ? 2 : 0), readOp = decodeOp + 10;
        constexpr uint64_t generation = (1ULL<<63) | 42;
        [WKWebView readySetVideoRoute:generation handler:^(uint64_t stream, NSData* packet, void (^reply)(NSData*)) {
            require(NSThread.isMainThread && stream, "Bad route thread or stream");
            if (!packet.length) {
                ++stats.close;
                printf("CLOSE stream=%llu\n", stream);
                [route submit:stream packet:NSData.data reply:reply];
                return;
            }
            uint32_t words[6];
            require(packet.length >= sizeof(words), "Missing video header");
            [packet getBytes:words length:sizeof(words)];
            const auto op = words[0];
            require(words[5] == packet.length - sizeof(words), "Malformed packet size");
            if (op == 14) {
                require(words[5] == 16 && words[1] == 1 && words[2] == 1, "Release format");
                NSData* token = [packet subdataWithRange:NSMakeRange(24,16)];
                if (![active containsObject:token]) ++stats.wrong;
                [active removeObject:token];
            } else if (op == decodeOp || op == readOp) {
                require(words[1] == movieWidth && words[2] == movieHeight, "Unexpected sample dimensions");
                if (op == decodeOp) ++stats.requests;
                else {
                    ++stats.read;
                    require(words[5] == 16, "Readback token size");
                    if (![active containsObject:[packet subdataWithRange:NSMakeRange(24,16)]]) ++stats.wrong;
                }
            } else {
                ++stats.fallback;
                printf("UNEXPECTED op=%u payload=%u\n", op, words[5]);
                reply(NSData.data);
                return;
            }
            bool forced = canvasPhase;
            [route submit:stream packet:packet reply:^(NSData* output) {
                require(NSThread.isMainThread, "Reply thread");
                if (op == decodeOp) {
                    if (output.length == 16) {
                        uint64_t token[2];
                        [output getBytes:token length:sizeof(token)];
                        if (!token[0] || !token[1] || [active containsObject:output]) ++stats.wrong;
                        [issued addObject:output];
                        [active addObject:output];
                        stats.maxLeases = std::max(stats.maxLeases, (unsigned)active.count);
                        ++stats.decoded;
                    } else ++stats.declined;
                } else if (op == readOp) {
                    if (output.length == size_t(movieWidth)*movieHeight*3/(hdr?1:2)) ++stats.readOK;
                } else if (op == 14) {
                    if (output.length == 1) ++stats.released;
                    else ++stats.releaseFailures;
                }
                printf("VIDEO op=%u bytes=%lu phase=%s active=%lu\n", op, (unsigned long)output.length,
                       forced ? "canvas" : "play", (unsigned long)active.count);
                reply(output);
            }];
        }];
        pump(.15);
        NSString* mime = hdr ? @"video/webm; codecs=vp09.02.51.10" : @"video/webm; codecs=vp9";
        if (mp4)
            mime = hdr ? @"video/mp4; codecs=hvc1.2.4.L63.B0" : @"video/mp4; codecs=avc1.42C015";
        auto* started = script(view, @R"JS(
          const v = document.querySelector('video');
          v.muted = true;
          if (!MediaSource.isTypeSupported(mime)) throw Error('Unsupported codec ' + mime);
          const failure = new Promise((_,reject) => {
            v.onerror = () => reject(Error('media error ' + v.error?.message));
            setTimeout(() => reject(Error('startup timed out '+v.readyState)),14000);
          });
          const once = (target, name) => Promise.race([
            new Promise(resolve => target.addEventListener(name,resolve,{once:true})),failure]);
          const ms = window.media = new MediaSource();
          const opening = once(ms,'sourceopen');
          v.src = URL.createObjectURL(ms);
          await opening;
          const source = ms.addSourceBuffer(mime);
          const updated = once(source,'updateend');
          source.appendBuffer(Uint8Array.from(atob(payload), c => c.charCodeAt(0)));
          await updated;
          ms.endOfStream();
          const s = window.stats = {frames:0,ordered:true,last:-1};
          function frame(now,m) {
            s.frames++; s.ordered &&= m.mediaTime >= s.last; s.last = m.mediaTime;
            if (!v.ended) v.requestVideoFrameCallback(frame);
          }
          v.requestVideoFrameCallback(frame);
          await Promise.race([v.play(), failure]);
          return {width:v.videoWidth,height:v.videoHeight,duration:v.duration,hdr:matchMedia('(dynamic-range: high)').matches};
        )JS", @{@"payload":[data base64EncodedStringWithOptions:0],@"mime":mime});
        require([started[@"width"] intValue] == movieWidth && [started[@"height"] intValue] == movieHeight, "Unexpected media dimensions");
        auto draw = ^bool (bool paused) {
            __block bool complete = false;
            __block NSData* commands = nil;
            [view readyDrawWidth:width height:height completionHandler:^(NSData* list) {
                commands = list;
                complete = true;
            }];
            waitUntil(^bool { return complete; });
            ++stats.draws;
            uint32_t transfer = 0;
            auto* token = movieToken(commands, transfer, stats);
            if (!token) {
                printf("DRAW paused=%d bytes=%lu no-reference\n", paused, (unsigned long)commands.length);
                return false;
            }
            require(hdr ? transfer == 6 : (transfer == 4 || transfer == 5), "Unexpected color transfer");
            ++stats.withToken;
            if (![issued containsObject:token]) ++stats.wrong;
            bool live = [active containsObject:token];
            if (!live) ++stats.late;
            __block NSData* rendered = nil;
            complete = false;
            [route renderWidth:width height:height commands:commands reply:^(NSData* value) {
                rendered = value;
                complete = true;
            }];
            waitUntil(^bool { return complete; });
            uint64_t page[2]{};
            if (rendered.length == 16) [rendered getBytes:page length:sizeof(page)];
            printf("DRAW paused=%d bytes=%lu transfer=%u live=%d page=%llu serial=%llu\n",
                   paused, (unsigned long)commands.length, transfer, live, page[0], page[1]);
            if (page[0] && page[1]) {
                ++stats.rendered;
                [painted addObject:token];
                return true;
            }
            ++stats.refused;
            return false;
        };
        double start = now();
        do {
            @autoreleasepool { draw(false); }
            pump(.024);
        } while (now()-start < 1.15);
        const auto moving = painted.count;
        auto* playback = script(view, @R"JS(
          const v = document.querySelector('video');
          v.pause();
          const q = v.getVideoPlaybackQuality();
          return {...window.stats,paused:v.paused,time:v.currentTime,ended:v.ended,dropped:q.droppedVideoFrames,total:q.totalVideoFrames};
        )JS", @{});
        pump(.055);
        const bool stationary = draw(true);
        const auto before = stats.read;
        canvasPhase = true;
        auto* pixels = script(view, @R"JS(
          const v = document.querySelector('video'), c = document.createElement('canvas');
          c.width=64; c.height=36;
          const ctx = c.getContext('2d',{willReadFrequently:true});
          function inspect() {
            ctx.clearRect(0,0,64,36);
            ctx.drawImage(v,0,0,64,36);
            const bytes = ctx.getImageData(0,0,64,36).data;
            let peak=0, opaque=0, checksum=0;
            for (let i=0;i<bytes.length;i+=4) {
              peak = Math.max(peak,bytes[i],bytes[i+1],bytes[i+2]);
              if (bytes[i+3] === 255) ++opaque;
              checksum = (checksum + bytes[i]*17 + bytes[i+1]*31 + bytes[i+2]*53) >>> 0;
            }
            return {peak,opaque,checksum};
          }
          const a=inspect(), b=inspect();
          return {...a,repeat:b.checksum===a.checksum,paused:v.paused,time:v.currentTime};
        )JS", @{});
        const auto forced = stats.read - before;
        script(view, @"const v = document.querySelector('video'); const old=v.src; v.removeAttribute('src'); v.load(); URL.revokeObjectURL(old); window.media=null; return {unloaded:true}", @{});
        pump(.55);
        [WKWebView readySetVideoRoute:0 handler:nil];
        [route stop];
        [window orderOut:nil];
        printf("MEASURE %s op=%u requested=%u returned=%u declined=%u fallback=%u draws=%u tokens=%u rendered=%u moving=%lu paused=%d refused=%u late=%u no-list=%u bitmap=%u readOp=%u pre=%u forced=%u readOK=%u released=%u releaseFail=%u closed=%u active=%lu peak=%u wrong=%u\n",
            argv[2], decodeOp, stats.requests,stats.decoded,stats.declined,stats.fallback,stats.draws,stats.withToken,stats.rendered,
            (unsigned long)moving,stationary,stats.refused,stats.late,stats.noList,stats.bitmap,readOp,before,forced,stats.readOK,
            stats.released,stats.releaseFailures,stats.close,(unsigned long)active.count,stats.maxLeases,stats.wrong);
        require(!hdr || [started[@"hdr"] boolValue], "HDR display capability missing");
        require([playback[@"ordered"] boolValue] && [playback[@"frames"] intValue] > 1 && [playback[@"paused"] boolValue]
            && ![playback[@"ended"] boolValue] && [playback[@"time"] doubleValue] > 0, "Movie did not play in order");
        require(stats.decoded && !stats.declined && !stats.fallback && !stats.wrong, "Decoder refused a frame or returned a wrong token");
        require(moving >= 2 && stationary && !stats.refused, "No reliable resident draws");
        require(!before && forced == 1 && stats.readOK == 1, "Expected one lazy canvas readback only");
        require([pixels[@"opaque"] intValue] == 64*36 && [pixels[@"peak"] intValue] > 10
            && [pixels[@"repeat"] boolValue] && [pixels[@"paused"] boolValue], "Empty or unstable canvas");
        require(stats.released && !stats.releaseFailures, "No confirmed retirement of resident frames");
        puts("PASS resident playback, presentation, release and lazy canvas readback");
    }
}
