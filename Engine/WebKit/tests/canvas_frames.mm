// SPDX-License-Identifier: GPL-3.0-only
// Test the external frame exporter itself. A correct readPixels() in the
// page is insufficient if the monitor receives a blank canvas or video.
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>
@interface WKWebView (ReadyExport)
- (void)readyDrawWidth:(NSInteger)width height:(NSInteger)height completionHandler:(void (^)(NSData *))completion;
@end
static void check(bool valid, const char* message)
{
    if (!valid) { fprintf(stderr, "%s\n", message); exit(1); }
}
static void waitFor(BOOL (^predicate)())
{
    NSDate* end = [NSDate dateWithTimeIntervalSinceNow:20];
    while (!predicate() && end.timeIntervalSinceNow > 0) {
        NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
        if (event) [NSApp sendEvent:event];
        [NSApp updateWindows];
    }
    check(predicate(), "Canvas fixture timeout");
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        check(argc==3, "canvas_frames blue.webm commands.bin");
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        auto* config = [WKWebViewConfiguration new];
        config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        config.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeNone;
        auto* view = [[WKWebView alloc] initWithFrame:NSMakeRect(0,0,320,192) configuration:config];
        check([view respondsToSelector:@selector(readyDrawWidth:height:completionHandler:)],"Ready WebKit required");
        auto* window = [[NSWindow alloc] initWithContentRect:view.bounds styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
        window.title=@"Ready · Local canvas test";
        window.contentView=view;
        [window center];
        [window orderFrontRegardless];
        [view loadHTMLString:@"<!doctype html><title>Frame</title><style>*{margin:0}body{background:black;display:grid;grid-template-columns:160px 160px}video{grid-column:span 2;object-fit:fill}</style><canvas id=gl width=160 height=96></canvas><canvas id=wg width=160 height=96></canvas><video width=320 height=96 muted playsinline></video>"
                     baseURL:[NSURL URLWithString:@"https://ready.invalid/"]];
        waitFor(^BOOL { return [view.title isEqualToString:@"Frame"] && !view.loading; });
        auto* clip = [NSData dataWithContentsOfFile:@(argv[1])];
        check(clip.length && clip.length < 1048576,"Supply a local synthetic blue clip");
        auto* draw = @R"JS(
          let video=document.querySelector('video');
          video.src=URL.createObjectURL(new Blob([Uint8Array.from(atob(payload), c=>c.charCodeAt(0))],{type:'video/webm'}));
          await video.play();
          await new Promise(resolve=>video.requestVideoFrameCallback(resolve));
          video.pause();
          const c = document.querySelector('#gl').getContext('webgl2',{preserveDrawingBuffer:true,antialias:false});
          c.clearColor(1,0,0,1); c.clear(c.COLOR_BUFFER_BIT);
          const adapter=await navigator.gpu.requestAdapter();
          const device=await adapter.requestDevice();
          const ctx=document.querySelector('#wg').getContext('webgpu');
          ctx.configure({device,format:'bgra8unorm'});
          const ce=device.createCommandEncoder();
          const pass=ce.beginRenderPass({colorAttachments:[{view:ctx.getCurrentTexture().createView(),
            clearValue:[0,1,0,1],loadOp:'clear',storeOp:'store'}]});
          pass.end();device.queue.submit([ce.finish()]);
          window.state={c,ctx,device,video};
          await device.queue.onSubmittedWorkDone();
          await new Promise(resolve=>requestAnimationFrame(()=>requestAnimationFrame(resolve)));
          return true;
        )JS";
        __block bool done=false;
        [view callAsyncJavaScript:draw arguments:@{@"payload":[clip base64EncodedStringWithOptions:0]} inFrame:nil inContentWorld:WKContentWorld.pageWorld
            completionHandler:^(id value, NSError* error) {
                if (error) NSLog(@"Canvas error %@",error);
                check([value boolValue],"Could not draw local canvas");
                done=true;
            }];
        waitFor(^BOOL {return done;});
        done=false;
        [view readyDrawWidth:320 height:192 completionHandler:^(NSData* bytes) {
            check(bytes.length && [bytes writeToFile:@(argv[2]) atomically:YES], "Missing paint commands");
            printf("Recorded %zu bytes\n", bytes.length);
            done=true;
        }];
        waitFor(^BOOL {return done;});
        [window orderOut:nil];
    }
}
