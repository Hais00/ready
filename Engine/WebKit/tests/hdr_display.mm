// SPDX-License-Identifier: GPL-3.0-only
// A synthetic monitor signal. No PCI service, display modes or real media.
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>

@interface WKWebView (ReadyHDRTest)
+ (void)readySetDisplayHDR:(BOOL)active;
+ (void)readySetVideoRoute:(uint64_t)route handler:(void (^)(uint64_t, NSData *, void (^)(NSData *)))handler;
@end

static void waitUntil(bool (^predicate)())
{
    auto* deadline = [NSDate dateWithTimeIntervalSinceNow:20];
    while (!predicate() && deadline.timeIntervalSinceNow > 0)
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    if (!predicate()) {
        fprintf(stderr, "Timed out waiting for the local display state\n");
        exit(1);
    }
}

static bool hdr(WKWebView *view)
{
    __block NSNumber* value = nil;
    [view evaluateJavaScript:@"document.querySelector('input').value === 'retained' ? matchMedia('(dynamic-range: high)').matches : null"
           completionHandler:^(id answer, NSError* error) {
        if (error || ![answer isKindOfClass:NSNumber.class]) exit(2);
        value = answer;
    }];
    waitUntil(^bool { return value != nil; });
    return value.boolValue;
}

int main()
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        if (![WKWebView respondsToSelector:@selector(readySetDisplayHDR:)]) return 3;
        auto* config = [WKWebViewConfiguration new];
        config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        auto* view = [[WKWebView alloc] initWithFrame:NSMakeRect(0,0,320,192) configuration:config];
        [view loadHTMLString:@"<!doctype html><title>Local</title><input>" baseURL:nil];
        waitUntil(^bool { return !view.loading && [view.title isEqualToString:@"Local"]; });
        __block bool assigned = false;
        [view evaluateJavaScript:@"document.querySelector('input').value = 'retained'" completionHandler:^(id, NSError* error) {
            assigned = !error;
        }];
        waitUntil(^bool { return assigned; });
        const bool original = hdr(view);
        [WKWebView readySetVideoRoute:1 handler:^(uint64_t, NSData*, void (^reply)(NSData*)) { reply(NSData.data); }];
        [WKWebView readySetDisplayHDR:YES];
        waitUntil(^bool { return hdr(view); });
        [WKWebView readySetVideoRoute:0 handler:nil];
        waitUntil(^bool { return hdr(view) == original; });
        printf("WebKit media query and document preserved, native=%d external=1 returned=%d\n", original, hdr(view));
    }
}
