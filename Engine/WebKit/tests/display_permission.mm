// SPDX-License-Identifier: GPL-3.0-only
// Default to cancellation. The optional positive test uses only an isolated
// red panel and a local test document. It never requests macOS permission.
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>

@interface WKWebView (ReadyCapture)
- (void)readyStopDisplayCapture;
- (BOOL)readyDisplayCaptureActive;
@end

@interface ConsentPage : WKWebView <WKUIDelegate>
@property NSUInteger requests;
@property BOOL validOrigin;
@property (strong) NSWindow *syntheticMirror;
@property BOOL syntheticTab;
@end

@implementation ConsentPage
- (void)readyChooseDisplayForOrigin:(NSString *)top requestingOrigin:(NSString *)requesting
    completionHandler:(void (^)(WKWebView *, NSWindow *))reply
{
    self.requests++;
    self.validOrigin = [top isEqualToString:@"https://ready.invalid"] && [requesting isEqualToString:top];
    if (self.validOrigin && self.syntheticMirror)
        reply(nil, self.syntheticMirror);
    else if (self.validOrigin && self.syntheticTab)
        reply(self, nil);
    else
        reply(nil, nil);
}
@end

static void waitFor(BOOL (^predicate)())
{
    auto* deadline = [NSDate dateWithTimeIntervalSinceNow:20];
    // AppKit's event queue carries window visibility changes. A run loop
    // alone leaves an otherwise visible test page occluded in WebKit.
    while (!predicate() && deadline.timeIntervalSinceNow > 0) {
        NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
        if (event)
            [NSApp sendEvent:event];
        [NSApp updateWindows];
    }
    if (!predicate()) {
        fprintf(stderr, "Timed out waiting for the local permission test\n");
        exit(1);
    }
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        if (![WKWebView instancesRespondToSelector:@selector(readyStopDisplayCapture)]
            || ![WKWebView instancesRespondToSelector:@selector(readyDisplayCaptureActive)]) {
            fprintf(stderr, "Requires Ready's display permission API\n");
            return 1;
        }
        auto* config = [WKWebViewConfiguration new];
        config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        auto* view = [[ConsentPage alloc] initWithFrame:NSMakeRect(0, 0, 320, 180) configuration:config];
        view.UIDelegate = view;
        auto* window = [[NSWindow alloc] initWithContentRect:view.bounds styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
        window.contentView = view;
        window.title = @"Ready · Local permission test";
        [window center];
        [window orderFrontRegardless];
        auto* html = @R"HTML(<!doctype html><meta charset="utf-8">
            <style>body{font:15px system-ui;padding:20px}</style>
            Checking display permission. Both requests will be cancelled automatically.
            <script>
            async function ready() {
                if (document.hidden) return;
                document.removeEventListener("visibilitychange", ready);
                // A page script without user activation cannot open the chooser.
                if (!isSecureContext || !navigator.mediaDevices?.getDisplayMedia) {
                    document.title = "Gesture: no secure display API";
                    return;
                }
                try {
                    const stream = await navigator.mediaDevices.getDisplayMedia({video:true});
                    stream.getTracks().forEach(t => t.stop());
                    document.title = "Gesture: unexpected grant";
                } catch (e) { document.title = "Gesture: " + e.name; }
            }
            document.addEventListener("visibilitychange", ready);
            ready();
            </script>)HTML";
        [view loadHTMLString:html baseURL:[NSURL URLWithString:@"https://ready.invalid/"]];
        waitFor(^BOOL { return !view.loading && [view.title hasPrefix:@"Gesture: "]; });
        if (![view.title isEqualToString:@"Gesture: InvalidStateError"] || view.requests || view.readyDisplayCaptureActive) {
            NSLog(@"Expected gesture rejection before the chooser, received %@, requests %lu", view.title, (unsigned long)view.requests);
            return 1;
        }
        auto* request = @R"JS(
          if (!isSecureContext) return 'insecure test context';
          if (document.hidden) return 'hidden test page';
          if (!navigator.mediaDevices) return 'media devices API missing';
          if (!navigator.mediaDevices.getDisplayMedia) return 'display API missing';
          try {
              const stream = await navigator.mediaDevices.getDisplayMedia({video:true, audio:true});
              stream.getTracks().forEach(t => t.stop());
              return 'unexpected grant';
          } catch (e) { return e.name; }
        )JS";
        for (unsigned i = 1; i <= 2; ++i) {
            __block NSString* answer = nil;
            [view callAsyncJavaScript:request arguments:@{} inFrame:nil inContentWorld:WKContentWorld.pageWorld
                completionHandler:^(id value, NSError* error) { answer = error.localizedDescription ?: [value description]; }];
            waitFor(^BOOL { return answer != nil; });
            if (!view.validOrigin || view.requests != i || view.readyDisplayCaptureActive || ![answer isEqualToString:@"NotAllowedError"]) {
                NSLog(@"Unexpected display result %@, requests %lu", answer, (unsigned long)view.requests);
                return 1;
            }
        }
        [view readyStopDisplayCapture];
        if (argc == 2 && !strcmp(argv[1], "--synthetic-sources")) {
            if (!CGPreflightScreenCaptureAccess())
                return 77;
            auto* panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(-80000, -50000, 320, 180)
                styleMask:NSWindowStyleMaskBorderless|NSWindowStyleMaskNonactivatingPanel backing:NSBackingStoreBuffered defer:NO];
            panel.identifier = @"app.ready.share.surface";
            panel.releasedWhenClosed = NO;
            panel.backgroundColor = NSColor.redColor;
            panel.ignoresMouseEvents = YES;
            panel.hasShadow = NO;
            panel.hidesOnDeactivate = NO;
            [panel orderBack:nil];
            for (NSScreen* screen in NSScreen.screens)
                if (NSIntersectsRect(screen.frame, panel.frame)) return 1;
            view.syntheticMirror = panel;
            auto* inspect = @R"JS(
              try {
                const stream = await navigator.mediaDevices.getDisplayMedia({video:true, audio:true});
                const track = stream.getVideoTracks()[0];
                window.testStream = stream;
                window.ended = false;
                track.addEventListener('ended', ()=>window.ended=true);
                const player=document.createElement('video'); player.muted=true;
                player.srcObject = stream;
                await player.play();
                await new Promise(resolve=>player.requestVideoFrameCallback(resolve));
                const canvas = document.createElement('canvas');canvas.width=1;canvas.height=1;
                const ctx=canvas.getContext('2d');ctx.drawImage(player,0,0,1,1);
                const pixel = ctx.getImageData(0,0,1,1).data;
                return [stream.getVideoTracks().length,stream.getAudioTracks().length,track.getSettings().displaySurface,
                        ...pixel].join(',');
              } catch(e) { return e.name+' '+e.message; }
            )JS";
            for (int pass=0; pass<2; ++pass) {
                __block NSString* answer = nil;
                [view callAsyncJavaScript:inspect arguments:@{} inFrame:nil inContentWorld:WKContentWorld.pageWorld
                    completionHandler:^(id value, NSError* error) { answer = error.localizedDescription ?: [value description]; }];
                waitFor(^BOOL { return answer != nil; });
                NSLog(@"Ready synthetic share %@, requests %lu, active %d", answer,(unsigned long)view.requests, view.readyDisplayCaptureActive);
                if (![answer hasPrefix:@"1,0,browser,"] || !view.readyDisplayCaptureActive) return 1;
                auto* values = [answer componentsSeparatedByString:@","];
                if (values.count != 7) return 1;
                if (pass && ([values[3] intValue] < 205 || [values[4] intValue] < 205 || [values[5] intValue] < 205)) return 1;
                if (!pass && ([values[3] intValue] < 205 || [values[4] intValue] > 45 || [values[5] intValue] > 45)) return 1;
                [view readyStopDisplayCapture];
                waitFor(^BOOL { return !view.readyDisplayCaptureActive; });
                __block NSNumber* ended = nil;
                [view callAsyncJavaScript:@"for (let i=0;i<80 && !window.ended;i++) await new Promise(r=>setTimeout(r,25)); return window.testStream.getVideoTracks()[0].readyState==='ended';" arguments:@{} inFrame:nil inContentWorld:WKContentWorld.pageWorld
                    completionHandler:^(id value, NSError* error) { ended = value ?: @NO; }];
                waitFor(^BOOL { return ended != nil; });
                if (!ended.boolValue) return 1;
                view.syntheticMirror=nil;
                view.syntheticTab=YES;
                [panel orderOut:nil];
            }
        }
        [window orderOut:nil];

        // A regular WKWebView in this fork must not expose display capture.
        auto* ordinary = [[WKWebView alloc] initWithFrame:view.bounds configuration:[WKWebViewConfiguration new]];
        [ordinary loadHTMLString:@"<!doctype html><script>document.title='Display: '+typeof navigator.mediaDevices?.getDisplayMedia</script>"
                         baseURL:[NSURL URLWithString:@"https://ready.invalid/"]];
        waitFor(^BOOL { return !ordinary.loading && [ordinary.title hasPrefix:@"Display: "]; });
        if (![ordinary.title isEqualToString:@"Display: undefined"]) {
            NSLog(@"Display API unexpectedly exposed to an ordinary view: %@", ordinary.title);
            return 1;
        }
        puts("Gesture required, two Ready prompts cancelled, no active display track, ordinary view excluded");
    }
}
