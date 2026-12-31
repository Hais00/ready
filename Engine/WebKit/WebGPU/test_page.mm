// SPDX-License-Identifier: GPL-3.0-only
// A live WebKit page, a simulated Ready owner, real Vulkan submission.
// The output must match on the Mac, the external route and after refusal.
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>
#include <atomic>

@interface WKWebView (ReadyWebGPUTest)
+ (void)readySetVideoRoute:(uint64_t)route handler:(void (^)(uint64_t, NSData *, void (^)(NSData *)))handler;
@end

static void check(bool passed, const char* message)
{
    if (!passed) {
        fprintf(stderr, "%s\n", message);
        exit(1);
    }
}

static void waitUntil(BOOL (^predicate)())
{
    auto* end = [NSDate dateWithTimeIntervalSinceNow:20];
    while (!predicate() && end.timeIntervalSinceNow > 0) {
        NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
        if (event) [NSApp sendEvent:event];
        [NSApp updateWindows];
    }
    check(predicate(), "Page timed out");
}

static NSString* evaluate(WKWebView* view, NSString* script, unsigned step)
{
    __block NSString* result = nil;
    [view callAsyncJavaScript:script arguments:@{@"step": @(step)} inFrame:nil inContentWorld:WKContentWorld.pageWorld
        completionHandler:^(id value, NSError* error) {
            if (error) NSLog(@"WebGPU %@", error);
            result = error ? @"error" : [value description];
        }];
    waitUntil(^BOOL { return result != nil; });
    return result;
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        check(argc == 4, "test_page ReadyWebGPU loader client");
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        check([WKWebView respondsToSelector:@selector(readySetVideoRoute:handler:)], "Missing Ready WebKit");
        auto* configuration = [WKWebViewConfiguration new];
        configuration.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        auto* view = [[WKWebView alloc] initWithFrame:NSMakeRect(0,0,320,240) configuration:configuration];
        auto* window = [[NSWindow alloc] initWithContentRect:view.bounds styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
        window.title = @"Ready · WebGPU test";
        window.contentView = view;
        [window center];
        [window orderFront:nil];
        [view loadHTMLString:@"<!doctype html><title>Local test</title><canvas width=64 height=64></canvas>" baseURL:[NSURL URLWithString:@"https://ready.invalid/"]];
        waitUntil(^BOOL { return [view.title isEqualToString:@"Local test"] && !view.loading; });
        auto* script = @R"JS(
          if(!navigator.gpu) return 'no GPU';
          if(!step) {
            const adapter=await navigator.gpu.requestAdapter();
            if(!adapter) return 'no adapter';
            window.dev=await adapter.requestDevice();
            window.ctx=document.querySelector('canvas').getContext('webgpu');
            ctx.configure({device:dev,format:'bgra8unorm',usage:GPUTextureUsage.RENDER_ATTACHMENT|GPUTextureUsage.COPY_SRC});
            const module = dev.createShaderModule({code:
              '@vertex fn v(@builtin(vertex_index) n:u32) -> @builtin(position) vec4f {'+
              'let p=array<vec2f,3>(vec2f(-0.9,-0.9),vec2f(0.9,-0.9),vec2f(0,0.9));return vec4f(p[n],0,1);}'+
              '@fragment fn f() -> @location(0) vec4f {return vec4f(1,0,0,1);}'});
            window.rp=dev.createRenderPipeline({layout:'auto',vertex:{module,entryPoint:'v'},
                fragment:{module,entryPoint:'f',targets:[{format:'bgra8unorm'}]}});
            window.cp=dev.createComputePipeline({layout:'auto',compute:{module:dev.createShaderModule({code:
              '@group(0) @binding(0) var<storage, read_write> a:array<u32>;'+
              '@compute @workgroup_size(4) fn run(@builtin(global_invocation_id) id: vec3u) {a[id.x]=a[id.x]*5u+7u;}'}),entryPoint:'run'}});
            window.a=dev.createBuffer({size:32,usage:GPUBufferUsage.STORAGE|GPUBufferUsage.COPY_DST|GPUBufferUsage.COPY_SRC});
            window.group=dev.createBindGroup({layout:cp.getBindGroupLayout(0), entries:[{binding:0,resource:{buffer:a}}]});
            window.counter=0;
          }
          ++counter;
          const t=ctx.getCurrentTexture();
          const out=dev.createBuffer({size:256*64+32,usage:GPUBufferUsage.COPY_DST|GPUBufferUsage.MAP_READ});
          dev.pushErrorScope('validation');
          const ce=dev.createCommandEncoder();
          const r=ce.beginRenderPass({colorAttachments:[{view:t.createView(),loadOp:'clear',storeOp:'store',clearValue:[0,0,1,1]}]});
          r.setPipeline(rp); r.draw(3); if(step===4) r.draw(3); r.end();
          ce.copyTextureToBuffer({texture:t},{buffer:out,bytesPerRow:256},[64,64]);
          const c=ce.beginComputePass(); c.setPipeline(cp); c.setBindGroup(0,group); c.dispatchWorkgroups(2); if(step===4) c.dispatchWorkgroups(2); c.end();
          ce.copyBufferToBuffer(a,0,out,256*64,32);
          const cb=ce.finish();
          dev.queue.writeBuffer(a,0,new Uint32Array([step,1,2,3,4,5,6,7]));
          dev.queue.submit([cb]);
          const err=await dev.popErrorScope(); if(err) return err.message;
          await out.mapAsync(GPUMapMode.READ);
          const words=new Uint32Array(out.getMappedRange());
          const answer=[counter,words[0].toString(16),words[32*64+32].toString(16),words[4096],words[4103]].join('/');
          out.unmap(); out.destroy(); return answer;
        )JS";
        auto* client = [NSTask new];
        client.executableURL = [NSURL fileURLWithPath:@(argv[1])];
        client.arguments = @[@(argv[2]), @(argv[3])];
        NSMutableDictionary* env = [NSProcessInfo.processInfo.environment mutableCopy];
        [env removeObjectForKey:@"DYLD_FRAMEWORK_PATH"];
        [env removeObjectForKey:@"DYLD_LIBRARY_PATH"];
        client.environment = env;
        auto* in = [NSPipe pipe];
        auto* out = [NSPipe pipe];
        client.standardInput = in;
        client.standardOutput = out;
        check([client launchAndReturnError:nil], "Cannot launch helper");
        __block unsigned render = 0, compute = 0, refused = 0;
        auto* work = dispatch_queue_create("test.ready.gpu", DISPATCH_QUEUE_SERIAL);
        for (unsigned step=0; step<5; ++step) {
            if (step==1 || step==2 || step==4) {
                [WKWebView readySetVideoRoute:step handler:^(uint64_t stream, NSData* packet, void (^reply)(NSData*)) {
                    if (!packet.length) { reply([NSData data]); return; }
                    uint32_t header[8];
                    check(stream && packet.length>=sizeof(header),"Short request");
                    [packet getBytes:header length:sizeof(header)];
                    check(header[0]==17 && header[5]+24==packet.length && header[6]==0x31574752, "Invalid WebGPU packet");
                    if (step==2) { ++refused; reply([NSData data]); return; }
                    if (header[7]==1) ++render;
                    else if (header[7]==2) ++compute;
                    else check(false, "Unknown pass");
                    const bool pixels = header[7]==1;
                    dispatch_async(work, ^{
                        [in.fileHandleForWriting writeData:packet];
                        NSData* size = [out.fileHandleForReading readDataOfLength:4];
                        check(size.length==4, "No reply");
                        uint32_t n=0;
                        [size getBytes:&n length:4];
                        check(n && n<=16*1024*1024, "Invalid length");
                        NSMutableData* value=[[out.fileHandleForReading readDataOfLength:n] mutableCopy];
                        check(value.length==n && n==(pixels ? 64*64*4 : 32),"Short reply");
                        if (step==1) {
                            // Only the test peer marks one output. Identical
                            // local rendering cannot satisfy this check.
                            NSUInteger offset = pixels ? (32*64+32)*4 : 0;
                            uint32_t before = 0;
                            [value getBytes:&before range:NSMakeRange(offset,4)];
                            check(before==(pixels ? 0xffff0000u : 12u), "Wrong raw hardware output");
                            uint32_t marker = pixels ? 0xff00ff00 : 1234;
                            [value replaceBytesInRange:NSMakeRange(offset,4) withBytes:&marker];
                        }
                        dispatch_async(dispatch_get_main_queue(), ^{reply(value);});
                    });
                }];
            } else [WKWebView readySetVideoRoute:0 handler:nil];
            auto* answer=evaluate(view, script, step);
            fprintf(stderr, "step=%u result=%s Vulkan render=%u compute=%u refused=%u\n",step,answer.UTF8String,render,compute,refused);
            auto* expected=step==4 ? @"5/ff0000ff/ffff0000/142/217" : step==1 ? @"2/ff0000ff/ff00ff00/1234/42" : [NSString stringWithFormat:@"%u/ff0000ff/ffff0000/%u/42",step+1,step*5+7];
            check([answer isEqualToString:expected],"GPU output mismatch");
        }
        [WKWebView readySetVideoRoute:0 handler:nil];
        [in.fileHandleForWriting closeFile];
        [client waitUntilExit];
        check(!client.terminationStatus && render==2 && compute==2 && refused==2, "WebGPU was not offloaded as expected");
        puts("Ready WebGPU live render and compute round trip passed");
    }
}
