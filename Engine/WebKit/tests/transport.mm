// SPDX-License-Identifier: GPL-3.0-only
// A local MSE timing probe. The client writes synthetic NV12 or P010
// into the launcher's shared slots. No GPU service or network page.
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>
#include <cstdio>
#import "TestRoute.h"

@interface WKWebView (ReadyHTMLTests)
+ (void)readySetDisplayHDR:(BOOL)active;
+ (void)readySetVideoRoute:(uint64_t)route handler:(void (^)(uint64_t, NSData *, void (^)(NSData *)))handler;
@end

static void require(bool ok, const char* message)
{
    if (!ok) {
        fprintf(stderr, "%s\n", message);
        exit(1);
    }
}

static void waitUntil(bool (^predicate)())
{
    auto* deadline = [NSDate dateWithTimeIntervalSinceNow:30];
    while (!predicate() && deadline.timeIntervalSinceNow > 0) {
        NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
        if (event)
            [NSApp sendEvent:event];
        [NSApp updateWindows];
    }
    require(predicate(), "HTML video timeout");
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        require(argc == 3, "usage: transport clip.webm pq|sdr");
        bool hdr = !strcmp(argv[2], "pq");
        auto* path = [NSString stringWithUTF8String:argv[1]];
        auto* data = [NSData dataWithContentsOfFile:path];
        require(data.length && data.length < 16 * 1024 * 1024, "Use a short local test clip");
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        require([WKWebView respondsToSelector:@selector(readySetVideoRoute:handler:)], "Ready WebKit required");
        [WKWebView readySetDisplayHDR:hdr];
        auto* config = [WKWebViewConfiguration new];
        config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        config.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeNone;
        auto* view = [[WKWebView alloc] initWithFrame:NSMakeRect(0, 0, 320, 192) configuration:config];
        auto* window = [[NSWindow alloc] initWithContentRect:view.bounds styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
        window.contentView = view;
        window.title = @"Ready · Synthetic HTML video";
        [window center];
        [window orderFrontRegardless];
        [view loadHTMLString:@"<!doctype html><title>Ready</title><body style='margin:0'><video muted playsinline width=320 height=192></video>"
                     baseURL:[NSURL URLWithString:@"https://ready.invalid/"]];
        waitUntil(^bool { return [view.title isEqualToString:@"Ready"] && !view.loading; });

        ReadyTestRoute* route = [ReadyTestRoute new];
        __block unsigned requests = 0, returned = 0, declined = 0;
        [WKWebView readySetVideoRoute:42 handler:^(uint64_t stream, NSData* packet, void (^reply)(NSData*)) {
            if (packet.length) {
                uint32_t header[6];
                [packet getBytes:header length:sizeof(header)];
                require(header[0] == (hdr ? 5u : 2u) && header[1] == 3840 && header[2] == 2160, "Wrong frame format");
                ++requests;
            }
            [route submit:stream packet:packet reply:^(NSData *pixels) {
                if (packet.length) {
                    if (pixels.length == 3840 * 2160 * 3 / (hdr ? 1 : 2)) ++returned;
                    else ++declined;
                }
                reply(pixels);
            }];
        }];
        auto* mime = hdr ? @"video/webm; codecs=vp09.02.51.10" : @"video/webm; codecs=vp9";
        auto* script = @R"JS(
            const video = document.querySelector('video');
            video.muted = true;
            const source = Uint8Array.from(atob(payload), c => c.charCodeAt(0));
            const once = (target, name) => new Promise(resolve => target.addEventListener(name, resolve, {once:true}));
            const failure = new Promise((_, reject) => {
                video.onerror = () => reject(Error('media error ' + video.error?.message));
                setTimeout(() => reject(Error('video stalled at '+video.currentTime+', readyState '+video.readyState)), 12000);
            });
            let frames = 0, last = -1, ordered = true;
            function paint(now,info) {
                ++frames;
                ordered &&= info.mediaTime >= last;
                last=info.mediaTime;
                video.requestVideoFrameCallback(paint);
            }
            video.requestVideoFrameCallback(paint);
            if (!MediaSource.isTypeSupported(mime)) throw Error('MSE does not support ' + mime);
            const ms = new MediaSource();
            const opened = once(ms,'sourceopen');
            video.src = URL.createObjectURL(ms);
            await Promise.race([opened, failure]);
            const buffer = ms.addSourceBuffer(mime);
            const updated = once(buffer, 'updateend');
            buffer.appendBuffer(source);
            await Promise.race([updated, failure]);
            ms.endOfStream();
            const ended = once(video, 'ended');
            await Promise.race([video.play(), failure]);
            const start = performance.now();
            await Promise.race([ended, failure]);
            const q = video.getVideoPlaybackQuality();
            return {hdr:matchMedia("(dynamic-range: high)").matches, frames, ordered, last,
                    total:q.totalVideoFrames, dropped:q.droppedVideoFrames, wall:(performance.now()-start)/1000,
                    time:video.currentTime, width:video.videoWidth, height:video.videoHeight};
        )JS";
        __block bool done = false;
        __block NSDictionary* result = nil;
        [view callAsyncJavaScript:script arguments:@{@"payload":[data base64EncodedStringWithOptions:0], @"mime":mime}
            inFrame:nil inContentWorld:WKContentWorld.pageWorld completionHandler:^(id value, NSError* error) {
                if (error)
                    NSLog(@"%@ %@", error, error.userInfo);
                result = value;
                done = true;
            }];
        waitUntil(^bool { return done; });
        [WKWebView readySetVideoRoute:0 handler:nil];
        [window orderOut:nil];
        printf("MEASURE %s requests=%u returned=%u refused=%u %s\n",argv[2], requests, returned,declined, result ? [[[NSString alloc] initWithData:[NSJSONSerialization dataWithJSONObject:result options:0 error:nil] encoding:NSUTF8StringEncoding] UTF8String] : "No result");

        if (!result || ![result[@"ordered"] boolValue] || (hdr && ![result[@"hdr"] boolValue]) || declined
            || [result[@"width"] intValue] != 3840 || [result[@"height"] intValue] != 2160 || !returned)
            return 1;
    }
}
