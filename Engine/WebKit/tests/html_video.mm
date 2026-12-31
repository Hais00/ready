// SPDX-License-Identifier: GPL-3.0-only
// xcrun clang++ -fobjc-arc -std=c++20 html_video.mm -framework AppKit -framework WebKit -o "$TMPDIR/html-video"
// Generate the synthetic local source, then run with Ready's framework paths:
// ffmpeg -f lavfi -i color=blue:s=160x96:r=12:d=2 -f lavfi -i anullsrc=r=48000:cl=stereo -t 2 -g 24 -pix_fmt yuv420p -color_range tv -c:v libvpx-vp9 -lag-in-frames 0 -auto-alt-ref 0 -c:a libopus "$TMPDIR/blue.webm"
// "$TMPDIR/html-video" vp9 "$TMPDIR/blue.webm" reject
// For AV1 WebM substitute -c:v libaom-av1 -cpu-used 8 -lag-in-frames 0.
// For H.264 fragmented MP4 use -c:v libx264 -profile:v baseline -bf 0
// -c:a aac -movflags frag_keyframe+empty_moov.
// For attach use a 6 s VP9 clip (-t 6, d=6 and -g 12) to keep key frames ahead of the renderer.
// For 10-bit fixtures use test_media.py. VP9 Profile 2 and HEVC Main 10
// carry BT.2020 PQ, AV1 Main carries BT.2020 HLG. For the unsupported
// case use VP9 -profile:v 2 -pix_fmt yuv420p10le -color_range pc
// and expect native pixels even while the simulated external route is live.
// READY_HDR_DRAW saves a validated Ready P010 display list in 10-bit decode mode.
// READY_HTML_PACKETS optionally writes this local clip's framed decoder
// requests for byte-for-byte replay through the simulated ReadyWebVideo.
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>
#include <cstdio>

@interface WKWebView (ReadyHTMLTests)
- (void)readyDrawWidth:(NSInteger)width height:(NSInteger)height completionHandler:(void (^)(NSData *))completion;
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

// A correct VideoFrame does not guarantee that WebCore's display-list
// exporter preserved its planes instead of flattening them to BGRA.
static void checkHDRDrawing(NSData* data, NSData* expected, unsigned transfer)
{
    size_t cursor = 0;
    bool found = false;
    while (cursor < data.length) {
        uint32_t header[16];
        require(data.length - cursor >= sizeof(header), "Short display command");
        [data getBytes:header range:NSMakeRange(cursor, sizeof(header))];
        cursor += sizeof(header);
        uint32_t width = header[11], height = header[12], type = header[14];
        require(width <= 8192 && height <= 8192 && type <= 2, "Invalid texture dimensions or transfer");
        size_t length = size_t(width) * height * (type ? 3 : 4);
        require(length <= data.length - cursor, "Truncated texture data");
        if (type) {
            require(type == transfer && width == 160 && height == 96 && length == expected.length, "Incorrect P010 display format");
            require(!memcmp(static_cast<const uint8_t*>(data.bytes) + cursor, expected.bytes, length), "P010 display pixels changed");
            found = true;
        }
        cursor += length;
    }
    require(found, "No BT.2020 P010 command");
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        require(argc == 4, "usage: html-video vp9|av1|h264|vp9-10|av1-10|hevc-10 blue.webm|blue.mp4 native|native-file|decode|reject|disconnect|attach|file|unsupported");
        auto* mode = [NSString stringWithUTF8String:argv[3]];
        auto* codec = [NSString stringWithUTF8String:argv[1]];
        auto* operations = @{@"vp9":@2, @"av1":@3, @"h264":@4, @"vp9-10":@5, @"av1-10":@6, @"hevc-10":@7};
        unsigned op = [operations[codec] unsignedIntValue];
        bool high = op >= 5;
        require(op && [@[@"native", @"native-file", @"decode", @"reject", @"disconnect", @"file", @"attach", @"unsupported"] containsObject:mode], "Unknown codec or mode");
        auto* path = [NSString stringWithUTF8String:argv[2]];
        auto* data = [NSData dataWithContentsOfFile:path];
        require(data.length && data.length < 1024 * 1024, "Use a short local test clip");
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        require([WKWebView respondsToSelector:@selector(readySetVideoRoute:handler:)], "Ready WebKit required");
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

        auto* output = NSProcessInfo.processInfo.environment[@"READY_HTML_PACKETS"];
        NSString* drawing = high && [mode isEqualToString:@"decode"] ? NSProcessInfo.processInfo.environment[@"READY_HDR_DRAW"] : nil;
        NSMutableData* packets = output ? [NSMutableData data] : nil;
        __block unsigned requests = 0;
        __block uint64_t active = 0;
        bool native = [mode hasPrefix:@"native"];
        bool unsupported = [mode isEqualToString:@"unsupported"];
        require(!unsupported || op == 2, "Use a full-range VP9 clip for unsupported mode");
        bool reject = [mode isEqualToString:@"reject"];
        bool disconnect = [mode isEqualToString:@"disconnect"];
        bool file = [mode hasSuffix:@"file"];
        bool attach = [mode isEqualToString:@"attach"];
        auto* green = [NSMutableData dataWithLength:160 * 96 * 3 / 2 * (high ? 2 : 1)];
        if (high) {
            // P010 stores ten significant bits at the high end of each
            // little-endian word. Odd components expose an 8-bit round trip.
            auto* words = static_cast<uint16_t*>(green.mutableBytes);
            for (size_t i = 0; i < green.length / 2; ++i)
                words[i] = (i < 160 * 96 ? 583 : (i & 1 ? 137 : 217)) << 6;
        } else {
            auto* pixels = static_cast<uint8_t*>(green.mutableBytes);
            memset(pixels, 145, 160 * 96);
            for (size_t i = 160 * 96; i < green.length; i += 2) {
                pixels[i] = 54;
                pixels[i + 1] = 34;
            }
        }
        auto install = ^{
            [WKWebView readySetVideoRoute:42 handler:^(uint64_t stream, NSData* packet, void (^reply)(NSData*)) {
                if (!packet.length)
                    return reply([NSData data]);
                uint32_t header[6];
                require(packet.length >= sizeof(header), "Short video message");
                [packet getBytes:header length:sizeof(header)];
                require(stream && header[0] == op && header[1] == 160 && header[2] == 96 && !header[3]
                    && header[4] <= 1 && header[5] && header[5] + sizeof(header) == packet.length, "Invalid HTML compressed frame");
                require(requests ? active == stream : header[4], "Bad stream start or identity");
                active = stream;
                if (!requests) {
                    const auto* payload = static_cast<const uint8_t*>(packet.bytes) + sizeof(header);
                    if (op == 4)
                        require(header[5] > 6 && !memcmp(payload, "\0\0\0\1", 4) && (payload[4] & 31) == 7, "Missing Annex B SPS");
                    if (op == 2 || op == 5)
                        require(header[5] > 4 && (payload[0] & 0xf0) == (op == 5 ? 0x90 : 0x80), "Unexpected VP9 profile");
                    if (op == 7)
                        require(header[5] > 6 && !memcmp(payload, "\0\0\0\1", 4) && ((payload[4] >> 1) & 63) == 32, "Missing Annex B VPS");
                }
                require(requests < 120 && packet.length < 1024 * 1024, "Unexpected fixture packet volume");
                [packets appendData:packet];
                ++requests;
                if (disconnect && requests == 7)
                    [WKWebView readySetVideoRoute:0 handler:nil];
                if (reject && requests == 7)
                    return reply([NSData data]);
                reply(green); // unmistakably different from the blue compressed source
            }];
        };
        if (!native && !attach)
            install();
        auto* mime = op == 2 ? @"video/webm; codecs=\"vp9,opus\"" : op == 3 ? @"video/mp4; codecs=\"av01.0.00M.08,mp4a.40.2\"" : @"video/mp4; codecs=\"avc1.42C00A,mp4a.40.2\"";
        if (unsupported || op == 5)
            mime = @"video/webm; codecs=\"vp09.02.10.10,opus\"";
        if (op == 6)
            mime = @"video/webm; codecs=\"av01.0.00M.10,opus\"";
        if (op == 7)
            mime = @"video/mp4; codecs=\"hvc1.2.4.L30.B0,mp4a.40.2\"";
        if (op == 3 && [path.pathExtension isEqualToString:@"webm"])
            mime = @"video/webm; codecs=\"av01.0.00M.08,opus\"";
        auto* script = @R"JS(
            const video = document.querySelector('video');
            video.muted = true;
            const source = Uint8Array.from(atob(payload), c => c.charCodeAt(0));
            const sample = document.createElement('canvas').getContext('2d', {willReadFrequently:true});
            const once = (target, name) => new Promise(resolve => target.addEventListener(name, resolve, {once:true}));
            const failure = new Promise((_, reject) => {
                video.onerror = () => reject(Error('media error ' + video.error?.message));
                setTimeout(() => reject(Error('video stalled at '+video.currentTime+', readyState '+video.readyState)), 12000);
            });
            let green = 0, blue = 0, last = -1, ordered = true;
            let colorCheck, captured = false;
            async function inspect() {
                const f = new VideoFrame(video);
                try {
                    const bytes = new Uint8Array(f.allocationSize());
                    const planes = await f.copyTo(bytes);
                    const values = planes.map(({offset, stride}, i) =>
                        new DataView(bytes.buffer).getUint16(offset + (i ? 24 : 48) * stride + (i ? 40 : 80) * 2, true));
                    const {primaries, transfer, matrix, fullRange} = f.colorSpace;
                    return {format:f.format, values, primaries, transfer, matrix, fullRange};
                } finally { f.close(); }
            }
            function paint(now, info) {
                sample.drawImage(video, 0, 0);
                const [r,g,b] = sample.getImageData(80,48,1,1).data;
                if (high ? g > Math.max(r,b) + 32 : g > 150 && r < 100 && b < 100) {
                    ++green;
                    if (high && !colorCheck) colorCheck = inspect().catch(e => ({error:String(e)}));
                    if (capture && !captured && info.mediaTime >= 0.25) {
                        captured = true;
                        video.pause();
                        document.title = 'capture';
                    }
                }
                if (high ? b > Math.max(r,g) + 32 : b > 150 && r < 100 && g < 100) ++blue;
                if (attach && info.mediaTime >= 0.3 && blue)
                    document.title = 'attach';
                ordered &&= info.mediaTime >= last;
                last = info.mediaTime;
                video.requestVideoFrameCallback(paint);
            }
            video.requestVideoFrameCallback(paint);
            let ms;
            if (file) video.src = URL.createObjectURL(new Blob([source], {type:mime.split(';')[0]}));
            else {
                if (!MediaSource.isTypeSupported(mime)) throw Error('MSE does not support ' + mime);
                ms = new MediaSource();
                const opened = once(ms,'sourceopen');
                video.src = URL.createObjectURL(ms);
                await Promise.race([opened, failure]);
                const buffer = ms.addSourceBuffer(mime);
                const updated = once(buffer, 'updateend');
                buffer.appendBuffer(source);
                await Promise.race([updated, failure]);
                ms.endOfStream();
            }
            const ended = once(video, 'ended');
            await Promise.race([video.play(), failure]);
            await Promise.race([ended, failure]);
            return {green, blue, ordered, last, audio:video.audioTracks?.length, time:video.currentTime,
                    color:colorCheck ? await colorCheck : null};
        )JS";
        __block bool done = false;
        __block NSDictionary* result = nil;
        [view callAsyncJavaScript:script arguments:@{@"payload":[data base64EncodedStringWithOptions:0], @"mime":mime, @"file":@(file), @"attach":@(attach), @"high":@(high), @"capture":@(drawing != nil)}
            inFrame:nil inContentWorld:WKContentWorld.pageWorld completionHandler:^(id value, NSError* error) {
                if (error)
                    NSLog(@"%@ %@", error, error.userInfo);
                result = value;
                done = true;
            }];
        if (attach) {
            waitUntil(^bool { return done || [view.title isEqualToString:@"attach"]; });
            require(!done && !requests, "Expected native playback before attachment");
            install();
        }
        if (drawing) {
            waitUntil(^bool { return done || [view.title isEqualToString:@"capture"]; });
            require(!done && requests, "Missing HDR test frame");
            __block bool exported = false;
            [view readyDrawWidth:320 height:192 completionHandler:^(NSData* bytes) {
                checkHDRDrawing(bytes, green, op == 6 ? 2 : 1);
                require([bytes writeToFile:drawing atomically:YES], "Cannot save HDR display list");
                exported = true;
            }];
            waitUntil(^bool { return exported; });
            [view evaluateJavaScript:@"document.querySelector('video').play(); true" completionHandler:nil];
        }
        waitUntil(^bool { return done; });
        [WKWebView readySetVideoRoute:0 handler:nil];
        [window orderOut:nil];
        NSLog(@"%@ %@ requests=%u output=%@", codec, mode, requests, result);
        if (output)
            require([packets writeToFile:output atomically:YES], "Cannot save test packets");
        require([result[@"ordered"] boolValue] && [result[@"last"] doubleValue] > 1.5 && [result[@"audio"] intValue] == 1, "Playback, timestamps or audio track lost");
        if (high && !native) {
            NSDictionary* color = result[@"color"];
            require([color isKindOfClass:NSDictionary.class] && [color[@"format"] isEqualToString:@"I420P10"]
                && [color[@"values"] isEqual:@[@583, @217, @137]], "P010 planes lost precision");
            require([color[@"primaries"] isEqualToString:@"bt2020"] && [color[@"matrix"] isEqualToString:@"bt2020-ncl"]
                && [color[@"transfer"] isEqualToString:(op == 6 ? @"hlg" : @"pq")] && [color[@"fullRange"] isEqual:@NO],
                "Incorrect HDR metadata");
        }
        if (native || unsupported)
            require(!requests && ![result[@"green"] intValue], "Unexpected external decode");
        else
            require(requests >= 7 && [result[@"green"] intValue], "External decoder did not reach video/canvas");
        if (native || unsupported || reject || disconnect || attach)
            require([result[@"blue"] intValue], "Native video output missing");
        if (!native && !unsupported && !reject && !disconnect && !attach)
            require(![result[@"blue"] intValue] && requests == 24, "Missing or mixed external video frames");
        if (reject || disconnect)
            require(requests == 7, "Unexpected submissions after route loss");
    }
}
