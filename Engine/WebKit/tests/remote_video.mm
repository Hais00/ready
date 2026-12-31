// SPDX-License-Identifier: GPL-3.0-only
// Run via test_remote.py. The page has a real HTTP video URL. Only isolated
// content worlds supply Ready's media adapter and read the rendered pixels.
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>
#include <cstdio>
#import "TestRoute.h"

@interface WKWebView (ReadyRemoteTest)
+ (void)readySetVideoRoute:(uint64_t)route handler:(void (^)(uint64_t, NSData *, void (^)(NSData *)))handler;
@end

static void require(bool condition, const char* message)
{
    if (!condition) {
        fprintf(stderr, "%s\n", message);
        exit(1);
    }
}

static void drain()
{
    NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]
                                           inMode:NSDefaultRunLoopMode dequeue:YES];
    if (event)
        [NSApp sendEvent:event];
    [NSApp updateWindows];
}

static void inject(WKWebViewConfiguration* config, WKContentWorld* world, NSString* source)
{
    auto* script = [[WKUserScript alloc] initWithSource:source injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                     forMainFrameOnly:YES inContentWorld:world];
    [config.userContentController addUserScript:script];
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        require(argc == 5, "usage: remote-video URL mode script-or-dash packet-output");
        auto* url = [NSURL URLWithString:[NSString stringWithUTF8String:argv[1]]];
        require([url.scheme isEqualToString:@"http"] && [url.host isEqualToString:@"127.0.0.1"] && url.port && !url.user && !url.password,
                "This test only loads the loopback server");
        auto* mode = [NSString stringWithUTF8String:argv[2]];
        const bool attach = [mode isEqualToString:@"attach"];
        const bool disconnect = [mode isEqualToString:@"disconnect"];
        const bool invalidate = [mode isEqualToString:@"invalidate"];
        const bool reject = [mode isEqualToString:@"reject"];
        const bool denied = [mode isEqualToString:@"denied"];
        const bool native = [mode isEqualToString:@"native"];
        const bool fallback = [mode isEqualToString:@"fallback"] || [mode isEqualToString:@"http-error"] || [mode isEqualToString:@"protected"];
        const bool external = !native && !attach;
        const bool adapted = strcmp(argv[3], "-");
        require([WKWebView respondsToSelector:@selector(readySetVideoRoute:handler:)], "Ready WebKit required");
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        auto* config = [WKWebViewConfiguration new];
        config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        config.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeNone;
        inject(config, WKContentWorld.pageWorld, @R"JS(
          document.addEventListener('loadstart', () => {
            if (globalThis.__readyRoute || globalThis.Hls || globalThis.webkit?.messageHandlers?.readyVideoFrame)
              document.documentElement.dataset.exposed = "yes";
          }, true);
        )JS");
        auto* observer = [WKContentWorld worldWithName:@"ReadyMediaObserverTest"];
        inject(config, observer, @R"JS(
          globalThis.result = {green:0, blue:0, opaque:0, last:-1, backwards:0, audio:0, ended:false, time:0, loads:0, resets:0};
          document.addEventListener('DOMContentLoaded', () => {
            const v = document.querySelector('video');
            const ctx = document.createElement('canvas').getContext('2d',{willReadFrequently:true});
            const read = () => {
              result.time = v.currentTime;
              result.audio = v.audioTracks?.length || 0;
              result.state = v.readyState;
              result.paused = v.paused;
              result.hidden = document.hidden;
              result.exposed = !!document.documentElement.dataset.exposed;
              result.error = v.error?.message || '';
              result.ended = v.ended;
              result.blob = v.currentSrc.startsWith('blob:');
            };
            let callback, lastCallback = -Infinity;
            const sample = () => {
              if (v.readyState < 2 || !v.videoWidth || v.seeking) return;
              try {
                ctx.drawImage(v, 0, 0);
                const [r,g,b] = ctx.getImageData(80,48,1,1).data;
                if (g > 150 && r < 100 && b < 100) {
                  if (!result.green) result.firstGreen = v.currentTime;
                  ++result.green;
                  result.lastGreen = v.currentTime;
                }
                if (b > 150 && r < 100 && g < 100) {
                  if (result.green && result.resumedBlue === undefined && !v.paused)
                    result.resumedBlue = v.currentTime;
                  ++result.blue;
                  result.lastBlue = v.currentTime;
                }
              } catch(e) {
                if (e.name === 'SecurityError') ++result.opaque;
                else result.pixelError = String(e);
              }
            };
            const frame = (now, info) => {
              read();
              sample();
              lastCallback = now;
              if (info.mediaTime + .12 < result.last) ++result.backwards;
              result.last = info.mediaTime;
              callback = v.requestVideoFrameCallback(frame);
            };
            // Swapping the resource can cancel an outstanding frame callback.
            // Re-arm the same observer on the same DOM element after each load.
            const arm = () => {
              if (callback !== undefined) v.cancelVideoFrameCallback(callback);
              callback = v.requestVideoFrameCallback(frame);
            };
            globalThis.readState = () => {
              read();
              if (!v.paused && performance.now() - lastCallback > 160) sample();
              return result;
            };
            v.addEventListener('loadstart', () => ++result.loads);
            v.addEventListener('emptied', () => ++result.resets);
            v.addEventListener('loadedmetadata', arm);
            v.addEventListener('playing', arm);
            for (const e of ['timeupdate','playing','ended','error','loadedmetadata']) v.addEventListener(e, read);
            read();
            arm();
          }, {once:true});
        )JS");
        auto* view = [[WKWebView alloc] initWithFrame:NSMakeRect(0, 0, 320, 192) configuration:config];
        ReadyTestRoute* route = nil;
        if (adapted) {
            auto* source = [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:argv[3]] encoding:NSUTF8StringEncoding error:nil];
            require(source.length, "Empty adapter");
            route = [[ReadyTestRoute alloc] initWithView:view source:source];
            require(route != nil, "Missing launcher integration");
            [route select:external];
        }
        auto* window = [[NSWindow alloc] initWithContentRect:view.bounds styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
        window.contentView = view;
        window.title = @"Ready · Local MP4 / HLS test";
        // Keep the synthetic player visible even if an MP4 run overlaps HLS.
        NSRect screen = NSScreen.mainScreen.visibleFrame;
        bool hls = [NSProcessInfo.processInfo.environment[@"READY_REMOTE_KIND"] isEqualToString:@"hls"];
        [window setFrameTopLeftPoint:NSMakePoint(hls ? NSMaxX(screen) - window.frame.size.width - 12 : NSMinX(screen) + 12, NSMaxY(screen) - 12)];
        [window orderFrontRegardless];

        auto* greenFrame = [NSMutableData dataWithLength:160 * 96 * 3 / 2];
        auto* bytes = static_cast<uint8_t*>(greenFrame.mutableBytes);
        memset(bytes, 145, 160 * 96);
        for (size_t i = 160 * 96; i < greenFrame.length; i += 2) {
            bytes[i] = 54;
            bytes[i+1] = 34;
        }
        auto* packets = [NSMutableData data];
        __block unsigned requests = 0;
        __block bool changed = false;
        __block bool routeApplied = false;
        double switchTime = 0;
        auto change = ^(bool enabled) {
            changed = true;
            [route select:enabled];
            routeApplied = route != nil;
        };
        auto install = ^{
            [WKWebView readySetVideoRoute:42 handler:^(uint64_t stream, NSData* packet, void (^reply)(NSData*)) {
                if (!packet.length)
                    return reply(NSData.data);
                uint32_t header[6];
                require(packet.length >= sizeof(header), "Short packet");
                [packet getBytes:header length:sizeof(header)];
                require(stream && header[0] == 4 && header[1] == 160 && header[2] == 96 && !header[3] && header[4] <= 1
                    && header[5] > 4 && header[5] < 1024 * 1024 && packet.length == sizeof(header) + header[5], "Bad AVC sample");
                require(requests || header[4], "Expected keyframe first");
                auto* payload = static_cast<const uint8_t*>(packet.bytes) + sizeof(header);
                require(!memcmp(payload, "\0\0\0\1", 4), "Expected Annex B");
                require(++requests <= 120 && packets.length <= (8 << 20), "Unexpected packet volume");
                [packets appendData:packet];
                if (invalidate && requests == 7)
                    [WKWebView readySetVideoRoute:0 handler:nil];
                reply((reject && requests >= 7) ? NSData.data : greenFrame);
            }];
        };
        if (external)
            install();
        else
            [WKWebView readySetVideoRoute:0 handler:nil];
        [view loadRequest:[NSURLRequest requestWithURL:url]];
        auto* deadline = [NSDate dateWithTimeIntervalSinceNow:18];
        __block NSDictionary* result = nil;
        __block bool pending = false;
        auto* next = NSDate.distantPast;
        while (deadline.timeIntervalSinceNow > 0) {
            @autoreleasepool {
                drain();
                if (pending || next.timeIntervalSinceNow > 0 || !view.URL)
                    continue;
                double time = [result[@"time"] doubleValue];
                if ([result[@"ended"] boolValue] && time > ((attach || disconnect) ? 4.65 : 2.65))
                    break;
                if (!changed && time >= 1.1 && ((attach && [result[@"blue"] intValue]) || (disconnect && [result[@"green"] intValue]))) {
                    switchTime = time;
                    if (attach) {
                        require(!requests, "External request before activation");
                        install();
                    } else
                        [WKWebView readySetVideoRoute:0 handler:nil];
                    change(attach);
                }
                pending = true;
                next = [NSDate dateWithTimeIntervalSinceNow:0.08];
                [view evaluateJavaScript:@"globalThis.readState?.()" inFrame:nil inContentWorld:observer completionHandler:^(id value, NSError*) {
                    if ([value isKindOfClass:NSDictionary.class])
                        result = value;
                    pending = false;
                }];
            }
        }
        [WKWebView readySetVideoRoute:0 handler:nil];
        [route close];
        [window orderOut:nil];
        NSData* json = result ? [NSJSONSerialization dataWithJSONObject:result options:0 error:nil] : nil;
        printf("mode=%s requests=%u switch=%.3f %s\n", argv[2], requests, switchTime, json ? [[[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding] UTF8String] : "no page");
        require([packets writeToFile:[NSString stringWithUTF8String:argv[4]] atomically:YES], "Cannot write framed packets");
        require([result[@"ended"] boolValue] && [result[@"time"] doubleValue] > ((attach || disconnect) ? 4.65 : 2.65)
                && [result[@"audio"] intValue] && ![result[@"error"] length] && !result[@"pixelError"], "Failed playback or lost audio track");
        require(![result[@"exposed"] boolValue], "Page world can reach the isolated adapter");
        if (!attach && !disconnect)
            require(![result[@"backwards"] intValue], "Nonmonotonic timestamps");
        unsigned blue = [result[@"blue"] unsignedIntValue], green = [result[@"green"] unsignedIntValue];
        if (native || fallback || denied) {
            require(!requests && !green, "Unexpected external video access");
            require(denied ? [result[@"opaque"] intValue] > 0 : blue > 0, "Missing native playback or CORS isolation");
        } else {
            require(requests >= 7 && green, "No external pixels in the element");
            if (attach || disconnect) {
                require(changed && routeApplied && blue, "Route did not change or initial/fallback pixels missing");
                double resumed = [result[attach ? @"firstGreen" : @"resumedBlue"] doubleValue];
                require(resumed >= switchTime - 0.25 && resumed <= switchTime + 1.25, "Playback position lost during route change");
                require([result[attach ? @"lastGreen" : @"lastBlue"] doubleValue] > 4.0, "New route was not retained");
            }
            if (reject || invalidate)
                require(requests == 7 && blue && result[@"resumedBlue"] && [result[@"lastBlue"] doubleValue] > 2.25,
                        "GPU refusal did not resume native decoding");
            if (!reject && !invalidate && !disconnect && !attach)
                require([result[@"lastGreen"] doubleValue] > 2.25, "External output did not persist to end");
        }
    }
}
