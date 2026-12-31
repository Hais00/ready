/* SPDX-License-Identifier: GPL-3.0-only */
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>

// Offline, build-time shaping of the setup wordmark.
int main(int argc, const char **argv)
{
    @autoreleasepool {
        if (argc != 3) return 2;
        NSApplication *app = NSApplication.sharedApplication;
        [app setActivationPolicy:NSApplicationActivationPolicyProhibited];
        NSError *readError = nil;
        NSString *script = [NSString stringWithContentsOfFile:@(argv[1])
                                                    encoding:NSUTF8StringEncoding error:&readError];
        if (!script) return 3;
        WKWebViewConfiguration *config = [WKWebViewConfiguration new];
        config.websiteDataStore = WKWebsiteDataStore.nonPersistentDataStore;
        WKWebView *view = [[WKWebView alloc] initWithFrame:CGRectMake(0, 0, 1, 1) configuration:config];
        [view loadHTMLString:@"<!doctype html><meta http-equiv='Content-Security-Policy' content=\"default-src 'none'; font-src data:; script-src 'unsafe-inline'\">" baseURL:nil];
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:20];
        while (view.loading && deadline.timeIntervalSinceNow > 0) {
            [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        }
        __block NSString *result = nil;
        __block BOOL done = NO;
        [view callAsyncJavaScript:script arguments:@{} inFrame:nil inContentWorld:WKContentWorld.pageWorld
                completionHandler:^(id value, NSError *error) {
            if (error) NSLog(@"Mask rendering failed: %@", error.userInfo);
            if (!error && [value isKindOfClass:NSString.class]) result = value;
            done = YES;
        }];
        while (!done && deadline.timeIntervalSinceNow > 0) {
            [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        }
        if (!result) return 4;
        NSData *bytes = [[NSData alloc] initWithBase64EncodedString:result options:0];
        return bytes.length > 64 && [bytes writeToFile:@(argv[2]) atomically:YES] ? 0 : 5;
    }
}
