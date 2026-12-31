// SPDX-License-Identifier: GPL-3.0-only
// Only synthetic screen properties and a local CSS page. No graphics
// adapter request, media, PCI service, account or display mode changes.
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>
#include <cstdio>

@interface WKWebView (ReadyColorTest)
+ (void)readySetDisplayDepth:(unsigned)depth space:(unsigned)space hdr:(BOOL)hdr;
- (void)readyDrawWidth:(NSInteger)width height:(NSInteger)height completionHandler:(void (^)(NSData *))completion;
@end

static void waitUntil(bool (^predicate)())
{
    auto* deadline = [NSDate dateWithTimeIntervalSinceNow:20];
    while (!predicate() && deadline.timeIntervalSinceNow > 0)
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
    if (!predicate()) {
        fprintf(stderr, "Timed out waiting for the local page\n");
        exit(1);
    }
}

static NSString* snapshot(WKWebView* view)
{
    __block NSString* value = nil;
    [view evaluateJavaScript:@"[matchMedia('(color: 10)').matches ? 10 : 8, matchMedia('(color-gamut: rec2020)').matches ? 3 : matchMedia('(color-gamut: p3)').matches ? 2 : 1, Number(matchMedia('(dynamic-range: high)').matches), document.querySelector('input').value].join('/')"
           completionHandler:^(id answer, NSError* error) {
        if (error || ![answer isKindOfClass:NSString.class]) exit(2);
        value = answer;
    }];
    waitUntil(^bool { return value != nil; });
    return value;
}

static void check(WKWebView* view, unsigned bits, unsigned space, bool hdr)
{
    [WKWebView readySetDisplayDepth:bits space:space hdr:hdr];
    auto* expected = [NSString stringWithFormat:@"%u/%u/%d/retained", bits, space, int(hdr)];
    waitUntil(^bool { return [snapshot(view) isEqualToString:expected]; });
    printf("Verified %s\n", expected.UTF8String);
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc != 2) return 1;
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
        [NSApp finishLaunching];
        if (![WKWebView respondsToSelector:@selector(readySetDisplayDepth:space:hdr:)]) return 3;
        auto* config = [WKWebViewConfiguration new];
        config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        auto* view = [[WKWebView alloc] initWithFrame:NSMakeRect(0,0,320,192) configuration:config];
        [view loadHTMLString:@"<!doctype html><title>Local</title><style>body{margin:0}div{height:64px}</style>"
            "<input hidden><div style='background:color(display-p3 1 0 0)'></div>"
            "<div style='background:color(rec2020 0 1 0)'></div>"
            "<div style='background:linear-gradient(to right,black,white)'></div>"
            baseURL:[NSURL URLWithString:@"https://ready.invalid/"]];
        waitUntil(^bool { return !view.loading && [view.title isEqualToString:@"Local"]; });
        __block bool assigned = false;
        [view evaluateJavaScript:@"document.querySelector('input').value = 'retained'" completionHandler:^(id, NSError* error) {
            assigned = !error;
        }];
        waitUntil(^bool { return assigned; });
        auto* initial = snapshot(view);
        check(view, 8, 1, false);
        check(view, 10, 1, false);
        check(view, 8, 2, false);
        check(view, 10, 2, false);
        check(view, 10, 3, false);
        __block bool exported = false;
        [view readyDrawWidth:320 height:192 completionHandler:^(NSData* bytes) {
            if (!bytes.length || ![bytes writeToFile:[NSString stringWithUTF8String:argv[1]] atomically:YES]) exit(4);
            exported = true;
        }];
        waitUntil(^bool { return exported; });
        check(view, 10, 3, true);
        [WKWebView readySetDisplayDepth:0 space:0 hdr:NO];
        waitUntil(^bool { return [snapshot(view) isEqualToString:initial]; });
        printf("Original screen restored, form and page preserved\n");
    }
}
