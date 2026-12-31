// SPDX-License-Identifier: GPL-3.0-only
// Test the real browser clock with synthetic external modes. No owner or monitor.
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>
#include <cstdio>

@interface WKWebView (ReadyRefreshTest)
- (void)readySetRefreshMilliHz:(unsigned)rate;
@end

static double now() { return NSProcessInfo.processInfo.systemUptime; }

static void waitUntil(bool (^done)())
{
    auto deadline = now() + 10;
    while (!done() && now() < deadline) {
        @autoreleasepool {
            auto* event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate dateWithTimeIntervalSinceNow:.002]
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
            if (event) [NSApp sendEvent:event];
            [NSApp updateWindows];
        }
    }
    if (!done()) {
        fprintf(stderr, "Refresh timeout\n");
        exit(1);
    }
}

static double measure(WKWebView *view, unsigned rate)
{
    [view readySetRefreshMilliHz:rate];
    __block bool done = false;
    __block double measured = 0;
    [view callAsyncJavaScript:@R"JS(
        return await new Promise(resolve => {
            let start, samples = 0, skip = 8;
            function draw(time) {
                if (skip) --skip;
                else if (start === undefined) start = time;
                else if (++samples && time - start >= 1100) {
                    resolve(1000 * samples / (time - start));
                    return;
                }
                document.body.style.backgroundColor = 'rgb(40,70,' + (samples % 150) + ')';
                requestAnimationFrame(draw);
            }
            requestAnimationFrame(draw);
        });
    )JS" arguments:@{} inFrame:nil inContentWorld:WKContentWorld.pageWorld completionHandler:^(id value, NSError* error) {
        if (error) NSLog(@"%@", error);
        measured = [value doubleValue];
        done = true;
    }];
    waitUntil(^bool { return done; });
    printf("rate_mHz=%u animation_callbacks_per_second=%.2f\n", rate, measured);
    fflush(stdout);
    return measured;
}

int main()
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        auto* config = [WKWebViewConfiguration new];
        config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        auto* view = [[WKWebView alloc] initWithFrame:NSMakeRect(0,0,320,192) configuration:config];
        if (![view respondsToSelector:@selector(readySetRefreshMilliHz:)]) return 2;
        auto* window = [[NSWindow alloc] initWithContentRect:view.bounds styleMask:NSWindowStyleMaskTitled
                                                    backing:NSBackingStoreBuffered defer:NO];
        window.contentView = view;
        window.title = @"Ready · Refresh test";
        [window center];
        [window orderFrontRegardless];
        [view loadHTMLString:@"<!doctype html><title>Ready</title><body>Refresh test</body>" baseURL:nil];
        waitUntil(^bool { return !view.loading && [view.title isEqualToString:@"Ready"]; });
        auto native = measure(view, 0);
        auto low = measure(view, 30000);
        auto high = measure(view, 120000);
        auto fractional = measure(view, 143982);
        auto restored = measure(view, 0);
        [window orderOut:nil];
        // Under load individual callbacks can be skipped. Test the mode
        // changes and removal of the 60 Hz ceiling, allowing for jitter.
        if (low < 18 || low > 36 || high < 70 || high > 132 || fractional < 70 || fractional > 157 ||
            native <= 0 || restored < native * .65 || restored > native * 1.35)
            return 1;
    }
}
