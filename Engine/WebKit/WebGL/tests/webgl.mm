// SPDX-License-Identifier: GPL-3.0-only
// A local Cocoa client. Only the test process alters one returned pixel so
// a local ANGLE fallback cannot accidentally satisfy the routing assertions.
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>
#include <csignal>
#include <initializer_list>

@interface WKWebView (ReadyWebGLTest)
+ (void)readySetVideoRoute:(uint64_t)route handler:(void (^)(uint64_t, NSData *, void (^)(NSData *)))handler;
@end

static void require(bool test, NSString *message)
{
    if (!test) {
        fprintf(stderr, "%s\n", message.UTF8String);
        exit(1);
    }
}

static void waitUntil(bool (^done)())
{
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:20];
    while (!done() && deadline.timeIntervalSinceNow > 0)
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    require(done(), @"WebGL test timed out");
}

static NSString *script(WKWebView *view, NSString *js)
{
    __block NSString *answer;
    [view evaluateJavaScript:js completionHandler:^(id result, NSError *error) {
        require(!error && [result isKindOfClass:NSString.class], error.description ?: @"No JavaScript result");
        answer = result;
    }];
    waitUntil(^bool { return answer != nil; });
    return answer;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        require(argc == 6, @"Use webgl --webkit HELPER LOADER CLIENT SWIFTSHADER");
        signal(SIGPIPE, SIG_IGN);
        [NSApplication sharedApplication];
        require([WKWebView respondsToSelector:@selector(readySetVideoRoute:handler:)], @"Load Ready's WebKit");
        NSPipe *input = NSPipe.pipe, *output = NSPipe.pipe;
        NSTask *task = [NSTask new];
        task.executableURL = [NSURL fileURLWithPath:@(argv[2])];
        task.arguments = @[@(argv[3]), @(argv[4])];
        task.environment = @{@"RASTER_TEST_ICD": @(argv[5])};
        task.standardInput = input;
        task.standardOutput = output;
        require([task launchAndReturnError:nil], @"Could not open the WebGL helper");
        auto *config = [WKWebViewConfiguration new];
        config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        auto *view = [[WKWebView alloc] initWithFrame:NSMakeRect(0, 0, 320, 240) configuration:config];
        auto *window = [[NSWindow alloc] initWithContentRect:view.bounds styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        window.contentView = view;
        [view loadHTMLString:@"<!doctype html><title>WebGL</title>" baseURL:[NSURL URLWithString:@"https://ready.invalid/"]];
        waitUntil(^bool { return [view.title isEqualToString:@"WebGL"] && !view.loading; });
        auto *source = @R"JS(
        (() => {
          const canvas = document.body.appendChild(document.createElement('canvas'));
          canvas.width = 64; canvas.height = 32;
          const options = OPTIONS;
          const gl = canvas.getContext('API', options);
          if (!gl) throw Error('No API');
          const actual = gl.getContextAttributes();
          if (actual.antialias !== (options.antialias !== false) ||
              actual.preserveDrawingBuffer !== !!options.preserveDrawingBuffer) throw Error('Changed context attributes');
          const p = gl.createProgram();
          function stage(type, source) {
            const shader = gl.createShader(type);
            gl.shaderSource(shader,source);
            gl.compileShader(shader);
            if (!gl.getShaderParameter(shader,gl.COMPILE_STATUS)) throw Error(gl.getShaderInfoLog(shader));
            gl.attachShader(p,shader);
          }
          stage(gl.VERTEX_SHADER, 'attribute vec2 v;void main(){gl_Position=vec4(v,0.0,1.0);}');
          stage(gl.FRAGMENT_SHADER, 'precision highp float;uniform vec4 u;void main(){gl_FragColor=u;}');
          gl.linkProgram(p); gl.useProgram(p);
          const v = gl.getAttribLocation(p,'v');
          const u = gl.getUniformLocation(p,'u');
          const data = gl.createBuffer();
          gl.bindBuffer(gl.ARRAY_BUFFER,data);
          gl.bufferData(gl.ARRAY_BUFFER,new Float32Array([-1,-1,1,-1,-1,1]),gl.STATIC_DRAW);
          gl.vertexAttribPointer(v,2,gl.FLOAT,false,0,0);
          gl.enableVertexAttribArray(v);
          const indices = gl.createBuffer();
          gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER,indices);
          gl.bufferData(gl.ELEMENT_ARRAY_BUFFER,new Uint16Array([0,1,2]),gl.STATIC_DRAW);
          gl.bindBuffer(gl.ARRAY_BUFFER,null);
          gl.activeTexture(gl.TEXTURE1);
          const retained = gl.createTexture();
          gl.bindTexture(gl.TEXTURE_2D, retained);
          const sampler = gl.createSampler?.();
          if (sampler) gl.bindSampler(1,sampler);
          const renderbuffer = gl.createRenderbuffer();
          gl.bindRenderbuffer(gl.RENDERBUFFER, renderbuffer);
          gl.pixelStorei(gl.UNPACK_ALIGNMENT, 8);
          window.paint = (indexed, green, scissor=false) => {
            gl.clearColor(0,0,1,1);
            gl.clear(gl.COLOR_BUFFER_BIT);
            gl.uniform4f(u,1-green,green,0,1);
            if (scissor) gl.enable(gl.SCISSOR_TEST);
            if (indexed) gl.drawElements(gl.TRIANGLES,3,gl.UNSIGNED_SHORT,0);
            else gl.drawArrays(gl.TRIANGLES,0,3);
            if (scissor) gl.disable(gl.SCISSOR_TEST);
            function pixel(x,y) {
              const out=new Uint8Array(4);
              gl.readPixels(x,y,1,1,gl.RGBA,gl.UNSIGNED_BYTE,out);
              return out.join(',');
            }
            const result = [pixel(2,2),pixel(63,31),pixel(0,0)];
            if (gl.getError() || gl.isContextLost() || gl.getParameter(gl.ARRAY_BUFFER_BINDING) !== null ||
                gl.getParameter(gl.ELEMENT_ARRAY_BUFFER_BINDING) !== indices ||
                gl.getParameter(gl.UNPACK_ALIGNMENT) !== 8 ||
                gl.getParameter(gl.ACTIVE_TEXTURE) !== gl.TEXTURE1 ||
                gl.getParameter(gl.TEXTURE_BINDING_2D) !== retained ||
                gl.getParameter(gl.RENDERBUFFER_BINDING) !== renderbuffer ||
                (sampler && gl.getParameter(gl.SAMPLER_BINDING) !== sampler) ||
                gl.getParameter(gl.CURRENT_PROGRAM) !== p) throw Error('Lost WebGL state');
            return result.join('/');
          };
          window.checkPrecision = (layout, texture, external) => {
            const half = layout === 2;
            if (half && !gl.getExtension('EXT_color_buffer_float') && !gl.getExtension('EXT_color_buffer_half_float'))
              throw Error('RGBA16F color attachment unavailable');
            const w = 63, h = 31, format = half ? gl.RGBA16F : gl.RGB10_A2;
            const fbo = gl.createFramebuffer();
            gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
            const image = texture ? gl.createTexture() : gl.createRenderbuffer();
            if (texture) {
              gl.bindTexture(gl.TEXTURE_2D, image);
              gl.texStorage2D(gl.TEXTURE_2D, 1, format, w, h);
              gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, image, 0);
              gl.bindTexture(gl.TEXTURE_2D, retained);
            } else {
              gl.bindRenderbuffer(gl.RENDERBUFFER, image);
              gl.renderbufferStorage(gl.RENDERBUFFER, format, w, h);
              gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, image);
              gl.bindRenderbuffer(gl.RENDERBUFFER, renderbuffer);
            }
            if (gl.checkFramebufferStatus(gl.FRAMEBUFFER) !== gl.FRAMEBUFFER_COMPLETE)
              throw Error('Incomplete high precision framebuffer');
            gl.disable(gl.DITHER);
            gl.viewport(0,0,w,h);
            gl.clearColor(0,0,1,1);
            gl.clear(gl.COLOR_BUFFER_BIT);
            const pack = gl.createBuffer(), unpack = gl.createBuffer();
            gl.bindBuffer(gl.PIXEL_PACK_BUFFER,pack);
            gl.bindBuffer(gl.PIXEL_UNPACK_BUFFER,unpack);
            gl.pixelStorei(gl.PACK_ALIGNMENT,8);
            gl.pixelStorei(gl.PACK_ROW_LENGTH,68);
            gl.pixelStorei(gl.UNPACK_ROW_LENGTH,68);
            const values = half ? [-0.125,0.50048828125,2.5,0.8125] : [257/1023,513/1023,891/1023,2/3];
            gl.uniform4f(u,...values);
            gl.drawArrays(gl.TRIANGLES,0,3);
            if (gl.getError() || gl.getParameter(gl.READ_FRAMEBUFFER_BINDING) !== fbo ||
                gl.getParameter(gl.DRAW_FRAMEBUFFER_BINDING) !== fbo ||
                gl.getParameter(gl.TEXTURE_BINDING_2D) !== retained ||
                gl.getParameter(gl.RENDERBUFFER_BINDING) !== renderbuffer ||
                gl.getParameter(gl.PIXEL_PACK_BUFFER_BINDING) !== pack ||
                gl.getParameter(gl.PIXEL_UNPACK_BUFFER_BINDING) !== unpack ||
                gl.getParameter(gl.PACK_ALIGNMENT) !== 8 || gl.getParameter(gl.UNPACK_ALIGNMENT) !== 8 ||
                gl.getParameter(gl.PACK_ROW_LENGTH) !== 68 || gl.getParameter(gl.UNPACK_ROW_LENGTH) !== 68 ||
                gl.getParameter(gl.CURRENT_PROGRAM) !== p) throw Error('Lost framebuffer state');
            gl.bindBuffer(gl.PIXEL_PACK_BUFFER,null);
            gl.bindBuffer(gl.PIXEL_UNPACK_BUFFER,null);
            gl.deleteBuffer(pack); gl.deleteBuffer(unpack);
            gl.pixelStorei(gl.PACK_ROW_LENGTH,0);
            gl.pixelStorei(gl.UNPACK_ROW_LENGTH,0);
            gl.pixelStorei(gl.PACK_ALIGNMENT,4);
            function check(x,y,expected) {
              const pixel = half ? new Float32Array(4) : new Uint32Array(1);
              gl.readPixels(x,y,1,1,gl.RGBA,half ? gl.FLOAT : gl.UNSIGNED_INT_2_10_10_10_REV,pixel);
              const n = pixel[0];
              const channels = half ? pixel : [n & 1023,(n >>> 10) & 1023,(n >>> 20) & 1023,n >>> 30];
              if (gl.getError() || !channels.every((v,i) => v === expected[i]))
                throw Error('Bad pixel at '+x+','+y+' got '+channels+' expected '+expected);
            }
            const inside = half ? values : [257,513,891,2];
            const marker = half ? [0.25,-0.5,2,1] : [13,26,529,1];
            check(2,2,inside);
            check(w-1,h-1,half ? [0,0,1,1] : [0,0,1023,3]);
            check(0,0,external ? marker : inside);
            gl.bindFramebuffer(gl.FRAMEBUFFER,null);
            gl.deleteFramebuffer(fbo);
            if (texture) gl.deleteTexture(image);
            else gl.deleteRenderbuffer(image);
            gl.viewport(0,0,canvas.width,canvas.height);
            gl.enable(gl.DITHER);
            return 'precise';
          };
          return paint(false,0);
        })()
        )JS";
        auto queue = dispatch_queue_create("ready.webgl.test", DISPATCH_QUEUE_SERIAL);
        __block unsigned completed = 0;
        uint64_t generation = 0;
        for (NSString *api in @[@"webgl", @"webgl2"]) {
          for (NSString *options in @[@"{antialias:false}", @"{antialias:false,preserveDrawingBuffer:true}", @"{}"]) {
            auto *fixture = [[source stringByReplacingOccurrencesOfString:@"API" withString:api]
                             stringByReplacingOccurrencesOfString:@"OPTIONS" withString:options];
            fprintf(stderr, "Testing %s %s\n", api.UTF8String, options.UTF8String);
            NSString *local = @"255,0,0,255/0,0,255,255/255,0,0,255";
            require([script(view, fixture) isEqualToString:local], @"Local baseline");
            const auto prior = completed;
            const bool precise = [api isEqualToString:@"webgl2"] && [options isEqualToString:@"{antialias:false}"];
            __block uint32_t layout = 0;
            [WKWebView readySetVideoRoute:++generation handler:^(uint64_t stream, NSData *packet, void (^reply)(NSData *)) {
                if (!packet.length) { reply(NSData.data); return; }
                uint32_t header[6];
                require(stream && packet.length > sizeof(header), @"Invalid packet");
                [packet getBytes:header length:sizeof(header)];
                require(packet.length >= 56, @"Missing WebGL draw state");
                uint32_t flags = 0;
                [packet getBytes:&flags range:NSMakeRange(52, 4)];
                const uint32_t target = layout;
                require(flags == ((target << 8) | ([options isEqualToString:@"{}"] ? 4u : 0u)), @"Wrong Vulkan target or sample count");
                const uint32_t width = target ? 63 : 64, height = target ? 31 : 32;
                require(header[0] == 16 && header[1] == width && header[2] == height && header[5] == packet.length - sizeof(header), @"WebGL framing");
                dispatch_async(queue, ^{
                    [input.fileHandleForWriting writeData:packet];
                    uint32_t length = 0;
                    NSData *prefix = [output.fileHandleForReading readDataOfLength:4];
                    require(prefix.length == 4, @"No WebGL reply");
                    [prefix getBytes:&length length:4];
                    require(length == width * height * (target == 2 ? 8 : 4), @"Helper declined WebGL");
                    NSMutableData *data = [[output.fileHandleForReading readDataOfLength:length] mutableCopy];
                    require(data.length == length, @"Truncated WebGL reply");
                    if (target == 2) {
                        _Float16 mark[]{0.25, -0.5, 2, 1};
                        [data replaceBytesInRange:NSMakeRange(0,sizeof(mark)) withBytes:mark];
                    } else {
                        uint32_t mark = target ? (13u | 26u << 10 | 529u << 20 | 1u << 30) : 0xff372c21u;
                        [data replaceBytesInRange:NSMakeRange(0,sizeof(mark)) withBytes:&mark];
                    }
                    dispatch_async(dispatch_get_main_queue(), ^{ ++completed; reply(data); });
                });
            }];
            [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.15]];
            auto *green = script(view, @"paint(false,1)");
            require([green isEqualToString:@"0,255,0,255/0,0,255,255/33,44,55,255"], [NSString stringWithFormat:@"%@ drawArrays %@", api, green]);
            auto *red = script(view, @"paint(true,0)");
            require([red isEqualToString:@"255,0,0,255/0,0,255,255/33,44,55,255"] && completed == prior + 2, @"Indexed draw missing");
            require([script(view, @"paint(false,0,true)") isEqualToString:local] && completed == prior + 2, @"Scissor fallback");
            if (precise) {
                for (uint32_t format : {1u, 2u}) {
                    layout = format;
                    for (NSString *texture in @[@"false", @"true"]) {
                        auto *check = [NSString stringWithFormat:@"checkPrecision(%u,%@,true)", layout, texture];
                        require([script(view, check) isEqualToString:@"precise"], @"Precision loss on external route");
                    }
                }
                layout = 0;
            }
            const unsigned routed = prior + (precise ? 6 : 2);
            require(completed == routed, @"Missing WebGL draw");
            [WKWebView readySetVideoRoute:0 handler:nil];
            [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.15]];
            if (precise)
                require([script(view, @"checkPrecision(2,true,false)") isEqualToString:@"precise"], @"Local half float fallback");
            require([script(view, @"paint(true,0)") isEqualToString:local] && completed == routed, @"Return to local ANGLE");
          }
        }
        [input.fileHandleForWriting closeFile];
        [task waitUntilExit];
        require(!task.terminationStatus, @"WebGL helper failed");
        printf("WebGL and WebGL2 on one page, %u routed draws, pixels, bindings and switch verified\n", completed);
    }
}
