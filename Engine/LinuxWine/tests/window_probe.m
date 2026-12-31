// SPDX-License-Identifier: GPL-3.0-only
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import "ReadyLinuxGameView.h"

// Drive the key-window callback deterministically without making this test
// the foreground app on the Mac that runs it.
@interface InputProbeWindow : NSWindow
@end
@implementation InputProbeWindow
- (BOOL)isKeyWindow { return YES; }
@end

int main(int argc, char **argv)
{
 @autoreleasepool {
  BOOL resident = argc == 7 && [@(argv[3]) isEqualToString:@"--resident-mode"];
  BOOL audio = argc == 4 && [@(argv[3]) hasPrefix:@"--audio"];
  if(argc!=3 && argc!=4 && !resident)return 64;
  NSString *inputArmed = argc == 4 ? @(argv[3]) : nil;
  [NSApplication sharedApplication];
  [NSApp setActivationPolicy:audio ? NSApplicationActivationPolicyProhibited : NSApplicationActivationPolicyAccessory];
  NSRect rect=NSMakeRect(0,0,640,420);
  NSError *error=nil;
  ReadyLinuxGameView *view=[[ReadyLinuxGameView alloc] initWithFrame:rect socketDirectory:@(argv[1]) guestHostPath:@(argv[2]) error:&error];
  if(!view){fprintf(stderr,"%s\n",error.localizedDescription.UTF8String);return 1;}
  if (audio) {
   // Exercise the same socket before the first window or frame, with no
   // foreground activation. The runner closes stdin after the last peer.
   if ([inputArmed isEqualToString:@"--audio-resident"]) {
    view.inputOnly = YES;
    if (![view configureResidentDisplayWidth:2560 height:1440 refreshHz:144]) return 26;
   }
   dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    (void)getchar();
    dispatch_async(dispatch_get_main_queue(), ^{ [view stop]; exit(0); });
   });
   [NSApp run];
   return 0;
  }
  Class windowClass = inputArmed ? InputProbeWindow.class : NSWindow.class;
  NSWindow *window=[[windowClass alloc] initWithContentRect:rect styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
  window.title=@"Ready Linux Wine presentation test";
  if (inputArmed && (![view configureResidentDisplayWidth:2560 height:1440 refreshHz:144] ||
                     [view configureResidentDisplayWidth:640 height:420 refreshHz:60])) exit(26);
  if (resident && ![view configureResidentDisplayWidth:[@(argv[4]) intValue]
                                               height:[@(argv[5]) intValue]
                                            refreshHz:[@(argv[6]) intValue]]) exit(26);
  window.contentView=view;
  [window center];
  [window makeKeyAndOrderFront:nil];
  if (resident) {
   [NSApp run];
   return 0;
  }
  if (inputArmed) {
   if (![window makeFirstResponder:view] || window.firstResponder != view) exit(24);
   [NSTimer scheduledTimerWithTimeInterval:0.03 repeats:YES block:^(NSTimer *timer) {
    if (![NSFileManager.defaultManager fileExistsAtPath:inputArmed]) return;
    [timer invalidate];
    if (view.layer.contents || window.contentView != view || NSApp.windows.count != 1) exit(23);
    [view residentDisplayDidPresent];
    NSEvent *(^key)(NSEventType, unsigned short, NSString *) = ^NSEvent *(NSEventType type, unsigned short code, NSString *chars) {
     return [NSEvent keyEventWithType:type location:NSZeroPoint modifierFlags:0 timestamp:0
                        windowNumber:window.windowNumber context:nil characters:chars
               charactersIgnoringModifiers:chars isARepeat:NO keyCode:code];
    };
    [view keyDown:key(NSEventTypeKeyDown, 0, @"a")];
    NSEvent *press = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:NSMakePoint(480,315)
                                 modifierFlags:0 timestamp:0 windowNumber:window.windowNumber
                                       context:nil eventNumber:1 clickCount:1 pressure:1];
    [view mouseDown:press];
    view.overlayVisible = YES;
    [view keyDown:key(NSEventTypeKeyDown, 11, @"b")];
    [view mouseDown:press];
    view.overlayVisible = NO;
    [view keyDown:key(NSEventTypeKeyDown, 8, @"c")];
    puts("READY_LINUX_RESIDENT_VIEW_INPUT"); fflush(stdout);
   }];
  }
  NSApplication *app=NSApp;
  view.firstFrame=^{puts("READY_LINUX_VIEW_FIRST_FRAME");fflush(stdout);};
  __block BOOL seen=NO;
  NSTimer *timer=[NSTimer scheduledTimerWithTimeInterval:0.03 repeats:YES block:^(NSTimer *timer){
   if(seen)return;
   CGImageRef image=(__bridge CGImageRef)view.layer.contents;
   if(!image)return;
   CFDataRef bytes=CGDataProviderCopyData(CGImageGetDataProvider(image));
   const UInt8 *p=CFDataGetBytePtr(bytes);
   for(CFIndex i=0;i+3<CFDataGetLength(bytes);i+=4){if(p[i]==153&&p[i+1]==102&&p[i+2]==51){seen=YES;break;}}
   CFRelease(bytes);
   if(seen){
    if(app.windows.count!=1||window.contentView!=view)exit(21);
    puts("READY_LINUX_WINE_FRAME_IN_EXISTING_WINDOW");fflush(stdout);
    [view stop]; exit(0);
   }
  }];
  (void)timer;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW,25*NSEC_PER_SEC),dispatch_get_main_queue(),^{[view stop];exit(22);});
  [NSApp run];
 }
}
