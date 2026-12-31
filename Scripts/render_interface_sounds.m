/* SPDX-License-Identifier: GPL-3.0-only */
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>

// OfflineAudioContext renders samples to memory without opening the audio output.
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
        [view loadHTMLString:@"<!doctype html><meta http-equiv='Content-Security-Policy' content=\"default-src 'none'; script-src 'unsafe-inline'\">" baseURL:nil];
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:20];
        while (view.loading && deadline.timeIntervalSinceNow > 0) {
            [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        }
        __block NSDictionary *result = nil;
        __block BOOL done = NO;
        [view callAsyncJavaScript:script arguments:@{} inFrame:nil inContentWorld:WKContentWorld.pageWorld
                completionHandler:^(id value, NSError *error) {
            if (!error && [value isKindOfClass:NSDictionary.class]) result = value;
            done = YES;
        }];
        while (!done && deadline.timeIntervalSinceNow > 0) {
            [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        }
        if (!result) return 4;
        for (NSString *name in @[@"pebble", @"pebble-back", @"crest", @"lantern"]) {
            NSString *encoded = result[name];
            if (![encoded isKindOfClass:NSString.class]) return 5;
            NSData *blob = [[NSData alloc] initWithBase64EncodedString:encoded options:0];
            NSString *file = [@(argv[2]) stringByAppendingPathComponent:[name stringByAppendingPathExtension:@"wav"]];
            if (blob.length < 48 || ![blob writeToFile:file options:NSDataWritingAtomic error:NULL]) return 6;
        }
        return 0;
    }
}
