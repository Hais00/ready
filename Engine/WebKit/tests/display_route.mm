// SPDX-License-Identifier: GPL-3.0-only
// Integration test for Ready's patched Cocoa API and GPU process. All
// documents and generated test pictures are local. No real card needed.
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>

@interface WKWebView (ReadyTests)
+ (void)readySetVideoRoute:(uint64_t)route handler:(void (^)(uint64_t, NSData *, void (^)(NSData *)))handler;
- (void)readyDrawWidth:(NSInteger)width height:(NSInteger)height completionHandler:(void (^)(NSData *))completion;
- (void)readyCaptureWidth:(NSInteger)width height:(NSInteger)height completionHandler:(void (^)(CGImageRef))completion;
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
    auto* deadline = [NSDate dateWithTimeIntervalSinceNow:20];
    while (!predicate() && deadline.timeIntervalSinceNow > 0)
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    require(predicate(), "Timed out waiting for the page");
}

int main()
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        require([WKWebView instancesRespondToSelector:@selector(readyDrawWidth:height:completionHandler:)]
                && [WKWebView respondsToSelector:@selector(readySetVideoRoute:handler:)]
                && [WKWebView instancesRespondToSelector:@selector(readyCaptureWidth:height:completionHandler:)],
                "Ready WebKit was not loaded");
        auto* configuration = [WKWebViewConfiguration new];
        configuration.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        auto* view = [[WKWebView alloc] initWithFrame:NSMakeRect(0, 0, 640, 360) configuration:configuration];
        auto* window = [[NSWindow alloc] initWithContentRect:view.bounds styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        window.contentView = view;
        [view loadHTMLString:@"<!doctype html><title>Test</title><body style='background:blue;margin:0'><div style='background:red;width:160px;height:80px'></div><div style='color:white;font-size:28px'>Ready</div><script>window.count=1</script>"
                     baseURL:[NSURL URLWithString:@"https://ready.invalid/"]];
        waitUntil(^bool { return [view.title isEqualToString:@"Test"] && !view.loading; });
        __block unsigned requests = 0;
        [WKWebView readySetVideoRoute:1 handler:^(uint64_t stream, NSData* packet, void (^reply)(NSData*)) {
            require([NSThread isMainThread] && stream, "Bad video dispatch");
            if (packet.length) {
                uint32_t header[6];
                require(packet.length >= sizeof(header), "Short video packet");
                [packet getBytes:header length:sizeof(header)];
                require(header[0] == 1 && header[1] == 640 && header[2] == 360
                    && header[5] == 640 * 360 * 3 / 2 && packet.length == sizeof(header) + header[5], "Wrong video frame");
                ++requests;
            }
            reply([NSData data]); // simulate hardware refusal, test VideoToolbox fallback
        }];
        __block bool done = false;
        [view readyDrawWidth:640 height:360 completionHandler:^(NSData* commands) {
            require(commands && commands.length <= 32*1024*1024, "No display list");
            size_t offset = 0;
            unsigned boxes = 0, textures = 0;
            while (offset < commands.length) {
                uint32_t record[16];
                require(commands.length - offset >= sizeof(record), "Short draw record");
                [commands getBytes:record range:NSMakeRange(offset, sizeof(record))];
                offset += sizeof(record);
                size_t bytes = size_t(record[11]) * record[12] * 4;
                require(bytes <= commands.length - offset, "Bad texture length");
                require(bytes < 640*360*4, "Unexpected full-page bitmap");
                offset += bytes;
                if (bytes) ++textures;
                else ++boxes;
            }
            require(boxes >= 2 && textures, "Expected independent boxes and glyphs");
            NSString* output = NSProcessInfo.processInfo.environment[@"READY_DRAW_FIXTURE"];
            if (output)
                require([commands writeToFile:output atomically:YES], "Could not write fixture");
            printf("Ready paint list %u solids %u resources %zu bytes\n", boxes, textures, offset);
            done = true;
        }];
        waitUntil(^bool { return done; });
        done = false;
        [view readyCaptureWidth:800 height:450 completionHandler:^(CGImageRef image) {
            require(image && CGImageGetWidth(image) == 800 && CGImageGetHeight(image) == 450, "Bad page dimensions");
            done = true;
        }];
        waitUntil(^bool { return done; });
        auto* script = @R"JS(
          const cfg = {codec:'avc1.640034', width:640, height:360, avc:{format:'annexb'}, bitrate:1500000};
          if (!(await VideoEncoder.isConfigSupported(cfg)).supported) throw Error('H264 unsupported');
          let frames=0, error;
          const encoder = new VideoEncoder({output: () => ++frames, error: e => error=e});
          encoder.configure(cfg);
          const canvas = document.createElement('canvas');
          canvas.width=640; canvas.height=360;
          const context = canvas.getContext('2d');
          for (let i=0; i<3; ++i) {
              context.fillStyle = i ? 'red' : 'blue'; context.fillRect(0,0,640,360);
              const frame = new VideoFrame(canvas,{timestamp:i*33333});
              encoder.encode(frame, {keyFrame:i===0});
              frame.close();
          }
          await encoder.flush();
          if (error) throw error;
          encoder.close();
          return frames;
        )JS";
        done = false;
        [view callAsyncJavaScript:script arguments:@{} inFrame:nil inContentWorld:WKContentWorld.pageWorld completionHandler:^(id result, NSError* error) {
            if (error) NSLog(@"%@",error);
            require(!error && [result integerValue] == 3, "Local encode fallback failed");
            done = true;
        }];
        waitUntil(^bool { return done; });
        require(requests == 1, "The browser did not attempt the external encoder exactly once");
        [WKWebView readySetVideoRoute:0 handler:nil];
        done = false;
        [view evaluateJavaScript:@"++window.count" completionHandler:^(id value, NSError* error) {
            require(!error && [value intValue] == 2, "Document state lost");
            done = true;
        }];
        waitUntil(^bool { return done; });
        puts("Ready WebKit capture, video route and fallback passed");
    }
}
