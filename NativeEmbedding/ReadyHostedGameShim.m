// SPDX-License-Identifier: GPL-3.0-only
// Experimental guest-local logical AppKit window and direct host drawable.
// Game windows stay off screen. Apple uses direct IOSurface import;
// an explicitly enabled external session writes only the completed BGRA frame.
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CAMetalDisplayLink.h>
#import <QuartzCore/CATransaction.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#import <os/lock.h>
#import <unistd.h>
#import <servers/bootstrap.h>
#import <pthread.h>
#import <math.h>
#import <execinfo.h>
#import <dlfcn.h>
#import <mach-o/dyld.h>
#import <crt_externs.h>
#import <stdatomic.h>
#import <fcntl.h>
#import <errno.h>
#import <sys/stat.h>
#import "ReadyHostedGameProtocol.h"
#import "ReadyHostedReplyWait.h"
#if defined(__arm64__)
#import "ReadyNativeMetal.h"
#import "ReadyNativeTransport.h"
static BOOL rhgExternalMetal;
#else
#define rhgExternalMetal NO
#endif
#import "RHGScrollEvent.h"
#import "RHGOverlayTransition.h"
#import "RHGSystemQuery.h"
#import "ReadyMetrics.h"
#include "ReadyMetrics.inc"

typedef struct {
    uint32_t window,width,height;
    uint64_t pixelFormat,deviceRegistryID;
    double scale;
    double logicalWidth,logicalHeight,quartzX,quartzY,cocoaX,cocoaY;
} RHGWindowMetadata;
static RHGWindowMetadata rhgMetadata;
// Updated only by Ready's nonce-authenticated overlay state event. Rendering
// experiments can stay dormant for the entire normal gameplay session.
static _Atomic bool rhgOverlayRequested;
static _Atomic unsigned rhgOffscreenWindows;
static _Atomic bool rhgOverlayGPUBlurRequested;
static _Atomic uint64_t rhgOverlayEpoch;
static os_unfair_lock rhgMetadataLock=OS_UNFAIR_LOCK_INIT;
static uint64_t rhgMetadataRequestID;
static RHGWindowMetadata rhgMetadataSnapshot(void){os_unfair_lock_lock(&rhgMetadataLock);RHGWindowMetadata value=rhgMetadata;os_unfair_lock_unlock(&rhgMetadataLock);return value;}
static void rhgConnect(void);
static void rhgInstallMetal(void);
static BOOL rhgRemoteLayerMode(void);
static BOOL rhgRemoteTraceEnabled(void);
static void rhgInstallRemoteLayer(void);
static void rhgStopRenderActivity(void);
static void rhgConfigureOverlayGPUBlur(BOOL enabled,uint64_t epoch);
static void rhgReceiveOverlayState(RHGInput input);
static void rhgReceiveOverlayAnimation(RHGInput input);
static IMP rhgOriginal(id object,SEL selector);
static void rhgHook(Class type,SEL selector,IMP hook);
static void rhgNoGestureProvider(void) {
    static dispatch_once_t once;dispatch_once(&once,^{
        const char text[]="{\"type\":\"hosted-shim-limitation\",\"reason\":\"cocoa-gesture-provider-unavailable\",\"privateGestureContextCreated\":false}\n";
        (void)write(STDERR_FILENO,text,sizeof text-1);
    });
}
static BOOL rhgMainImageCaller(void *address) {
    // DYLD_INSERT_LIBRARIES can occupy image index zero. Identify the unique
    // executable header by its Mach-O type instead of assuming load-list order.
    static const struct mach_header *executable;static dispatch_once_t once;
    dispatch_once(&once,^{
        uint32_t count=_dyld_image_count();if(count>8192)return;
        for(uint32_t i=0;i<count;i++){const struct mach_header *header=_dyld_get_image_header(i);
            if(header&&header->filetype==MH_EXECUTE){if(executable){executable=NULL;return;}executable=header;}}
    });
    Dl_info info={0};return executable&&address&&dladdr(address,&info)&&info.dli_fbase==(const void*)executable;
}
#define RHG_MAIN_CALLER() rhgMainImageCaller(__builtin_extract_return_addr(__builtin_return_address(0)))
static void rhgFail(NSString *reason) __attribute__((noreturn));
static NSString *rhgSafeMetadata(const char *value) {
    if(!value)return nil;size_t length=strnlen(value,257);if(!length||length>256)return nil;
    for(size_t i=0;i<length;i++)if((unsigned char)value[i]<32||(unsigned char)value[i]>126)return nil;
    return [[NSString alloc]initWithBytes:value length:length encoding:NSASCIIStringEncoding];
}
static NSArray *rhgSafeCalleeStack(void) {
    void *frames[12];int count=backtrace(frames,12);NSMutableArray *result=[NSMutableArray new];
    for(int i=2;i<count&&result.count<8;i++){
        Dl_info info={0};if(!dladdr(frames[i],&info))continue;
        const char *image=info.dli_fname?strrchr(info.dli_fname,'/'):NULL;
        image=image?image+1:info.dli_fname;
        [result addObject:@{@"image":rhgSafeMetadata(image)?:@"unavailable",@"symbol":rhgSafeMetadata(info.dli_sname)?:@"unavailable"}];
    }
    return result;
}
static void rhgFailSelector(NSString *reason,Class requested,SEL selector) __attribute__((noreturn));
static void rhgFailSelector(NSString *reason,Class requested,SEL selector) {
    rhgStopRenderActivity();
    NSMutableDictionary *value=[@{@"type":@"hosted-shim-refused",@"reason":reason?:@"unsupported",
        @"realGuestWindowInitializers":@(atomic_load(&rhgOffscreenWindows)),
        @"hiddenGuestWindowFallback":@(atomic_load(&rhgOffscreenWindows)!=0),@"GPUCopyFallback":@NO}mutableCopy];
    NSString *name=rhgSafeMetadata(selector?sel_getName(selector):NULL);
    NSString *type=rhgSafeMetadata(requested?class_getName(requested):NULL);
    Method method=requested&&selector?class_getInstanceMethod(requested,selector):NULL;
    NSString *encoding=rhgSafeMetadata(method?method_getTypeEncoding(method):NULL);
    value[@"selector"]=name?:@"unavailable";value[@"requestedClass"]=type?:@"unavailable";value[@"methodEncoding"]=encoding?:@"unavailable";
    if(NSApp){NSApplicationActivationPolicy policy=NSApp.activationPolicy;
        value[@"guestActivationPolicy"]=policy==NSApplicationActivationPolicyAccessory?@"accessory":policy==NSApplicationActivationPolicyRegular?@"regular":policy==NSApplicationActivationPolicyProhibited?@"prohibited":@"unavailable";}
    value[@"calleeStack"]=rhgSafeCalleeStack(); // Names only; never addresses, paths or arguments.
    NSData *data=[NSJSONSerialization dataWithJSONObject:value options:0 error:nil];
    if(data){fwrite(data.bytes,1,data.length,stderr);fputc('\n',stderr);fflush(stderr);}_exit(77);
}
static void rhgFail(NSString *reason) {
    rhgStopRenderActivity();
    NSDictionary *value=@{@"type":@"hosted-shim-refused",@"reason":reason?:@"unsupported",
        @"realGuestWindowInitializers":@(atomic_load(&rhgOffscreenWindows)),
        @"hiddenGuestWindowFallback":@(atomic_load(&rhgOffscreenWindows)!=0),@"GPUCopyFallback":@NO};
    NSData *data=[NSJSONSerialization dataWithJSONObject:value options:0 error:nil];
    if(data){fwrite(data.bytes,1,data.length,stderr);fputc('\n',stderr);fflush(stderr);}
    _exit(77);
}

// The Ready renderer draws, in its own process or in this one.
static BOOL rhgWantsExternalMetal(void){
#if defined(__arm64__)
    return getenv("READY_NATIVE_GPU_FD")!=NULL || RNMLocalSelected();
#else
    return getenv("READY_NATIVE_GPU_FD")!=NULL;
#endif
}
static BOOL rhgRemoteLayerMode(void){
    static BOOL enabled;static dispatch_once_t once;
    dispatch_once(&once,^{const char *value=getenv("READY_HOSTED_GAME_TRANSPORT");enabled=value&&strcmp(value,"remote-layer")==0;});return enabled;
}
static BOOL rhgRemoteTraceEnabled(void){
    static BOOL enabled;static dispatch_once_t once;
    dispatch_once(&once,^{const char *value=getenv("RHG_REMOTE_TRACE");enabled=value&&strcmp(value,"1")==0;});return enabled;
}
// These declarations describe system runtime selectors; no Apple implementation
// or proprietary framework binary is bundled with this GPL shim.
@interface RHGRemoteContext:NSObject
+(void)setAllowsCGSConnections:(BOOL)allowed;
+(instancetype)remoteContextWithOptions:(NSDictionary*)options;
@property(nonatomic,strong)CALayer *layer;
@property(nonatomic,readonly)uint32_t contextId;
@end

@interface RHGWeakWindow:NSObject
@property(weak)id window;
@end
@implementation RHGWeakWindow @end
@interface RHGLogicalWindow:NSObject
@property(copy)NSString *title;
@property(nonatomic,strong)NSView *contentView;
@property(nonatomic,weak)id delegate;
@property NSRect frame;
@property NSSize contentAspectRatio; // Guest hint only; Ready owns host geometry.
@property NSSize minSize,maxSize,contentMinSize,contentMaxSize;
@property NSSize resizeIncrements,contentResizeIncrements,aspectRatio;
@property NSWindowStyleMask styleMask;
@property BOOL titlebarAppearsTransparent;
@property(copy) NSString *logicalAutosaveName;
@property BOOL releasedWhenClosed,opaque,acceptsMouseMovedEvents,ignoresMouseEvents;
@property(nonatomic)BOOL visible;
@property BOOL notifiedKey,notifiedMain;
@property NSWindowCollectionBehavior collectionBehavior;
@property NSInteger level;
@property(strong)NSColor *backgroundColor;
@property(strong)NSResponder *firstResponder;
@property Class requestedClass;
// Explicitly virtualized selectors measured in the pinned Cyberpunk GameWindow.
// Its original IMPs expect NSWindow/subclass ivars and are NEVER invoked here.
@property BOOL m_isFullscreenMode,m_isActivatePhotoMode,m_hitWorldWidgetStatus,m_isMinimized,m_isActive;
@property BOOL m_clamshellStateChanged,m_ignoreNextMouseMove,m_isMirrorMode,m_forceUpdate,m_resolutionChanged;
@property NSSize m_windowResolution,m_systemResolution;
@property(nonatomic,strong)NSView *m_view;
@property unsigned char m_windowModeWillBe;
@property int m_monitorIdx,m_monitorsCount;
@property uint32_t m_displayID;
@end
static RHGLogicalWindow *rhgWindow;
static unsigned rhgWindowCount;
static char rhgViewWindowKey;
static IMP rhgOriginalViewWindow;
static BOOL rhgFocused=YES;
// Swift can construct NSWindow without sending +alloc. In that case preserve
// the real responder chain and SwiftUI layout, but never order the window on
// screen. Legacy GameWindow subclasses use the original logical-window path.
static __weak NSWindow *rhgCocoaWindow;
static BOOL rhgCocoaVisible;
static id rhgGuestWindow(void){return rhgCocoaWindow ?: (id)rhgWindow;}
static BOOL rhgGuestVisible(void){return rhgCocoaWindow ? rhgCocoaVisible : rhgWindow.visible;}
static void rhgCocoaFocus(NSWindow *window,BOOL key) {
    if(!window)return;
    NSNotificationName name=key ? NSWindowDidBecomeKeyNotification : NSWindowDidResignKeyNotification;
    [NSNotificationCenter.defaultCenter postNotificationName:name object:window];
}
static void rhgCocoaOrder(NSWindow *window,SEL selector,NSWindowOrderingMode mode,NSInteger relative){
    (void)selector;(void)relative;
    // AppKit sometimes orders a hidden utility window out during setup.
    if(mode==NSWindowOut && window!=rhgCocoaWindow)return;
    if(rhgWindow || (rhgCocoaWindow && window!=rhgCocoaWindow))rhgFail(@"multiple-game-windows");
    rhgConnect();
    if(!rhgCocoaWindow){
        rhgCocoaWindow=window;rhgCocoaVisible=NO;
        atomic_fetch_add(&rhgOffscreenWindows,1);
        if(window.styleMask & NSWindowStyleMaskTitled){
            // A separately framed NSHostingView would otherwise export the
            // traffic lights, title bar and rounded window corners into Ready.
            NSWindowStyleMask style=window.styleMask & ~NSWindowStyleMaskFullSizeContentView;
            NSSize size=[NSWindow contentRectForFrameRect:window.frame styleMask:style].size;
            window.styleMask=NSWindowStyleMaskBorderless;
            if(size.width>0 && size.height>0)[window setContentSize:size];
        }
    }
    BOOL visible=mode!=NSWindowOut;
    if(visible==rhgCocoaVisible)return;
    rhgCocoaVisible=visible;
    if(visible) {
        NSView *root=window.contentView;
        [root layoutSubtreeIfNeeded];
        [root displayIfNeeded];
    }
    NSNotificationCenter *center=NSNotificationCenter.defaultCenter;
    [center postNotificationName:NSWindowDidChangeOcclusionStateNotification object:window];
    [center postNotificationName:visible ? NSWindowDidBecomeMainNotification : NSWindowDidResignMainNotification object:window];
    if(rhgFocused)rhgCocoaFocus(window,visible);
}
static void rhgCocoaFront(NSWindow *window,SEL selector,id sender){
    (void)sender;rhgCocoaOrder(window,selector,NSWindowAbove,0);
}
static void rhgCocoaFrontRegardless(NSWindow *window,SEL selector){rhgCocoaFront(window,selector,nil);}
static void rhgCocoaOut(NSWindow *window,SEL selector,id sender){
    (void)sender;rhgCocoaOrder(window,selector,NSWindowOut,0);
}
static BOOL rhgCocoaIsVisible(NSWindow *window,SEL selector){
    if(window==rhgCocoaWindow)return rhgCocoaVisible && (selector!=@selector(isKeyWindow) || rhgFocused);
    return ((BOOL(*)(id,SEL))rhgOriginal(window,selector))(window,selector);
}
static NSWindowOcclusionState rhgCocoaOcclusion(NSWindow *window,SEL selector){
    if(window==rhgCocoaWindow)return rhgCocoaVisible ? NSWindowOcclusionStateVisible : 0;
    return ((NSWindowOcclusionState(*)(id,SEL))rhgOriginal(window,selector))(window,selector);
}
static void rhgSynchronizeLogicalFocus(RHGLogicalWindow *window);
static NSDictionary<NSNotificationName,NSString*> *rhgFocusDelegateNotifications(void){
    static NSDictionary *values;static dispatch_once_t once;dispatch_once(&once,^{values=@{
        NSWindowDidBecomeKeyNotification:@"windowDidBecomeKey:",NSWindowDidResignKeyNotification:@"windowDidResignKey:",
        NSWindowDidBecomeMainNotification:@"windowDidBecomeMain:",NSWindowDidResignMainNotification:@"windowDidResignMain:"};});return values;
}
// The real guest owns no visible WindowServer window. Tell Foundation about
// this finite user-initiated rendering session without disabling idle sleep.
// Only authenticated POLL focus edges can acquire a token; repeated edges are
// idempotent. This state is independent of the logical window/Main run loop.
static NSLock *rhgRenderActivityLock(void){
    static NSLock *lock;static dispatch_once_t once;
    dispatch_once(&once,^{lock=[NSLock new];});return lock;
}
static id<NSObject> rhgRenderActivityToken;
static BOOL rhgRenderActivityStopped;
static void rhgSetRenderActivity(BOOL focused){
    NSLock *lock=rhgRenderActivityLock();[lock lock];
    if(focused&&!rhgRenderActivityStopped){
        if(!rhgRenderActivityToken)rhgRenderActivityToken=[NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep reason:@"Hosted game active in Ready"];
    }else if(rhgRenderActivityToken){
        id<NSObject> token=rhgRenderActivityToken;rhgRenderActivityToken=nil;
        [NSProcessInfo.processInfo endActivity:token];
    }
    [lock unlock];
}
static void rhgActivityForTrustedFocus(RHGInput input){
    if(input.type==RHG_FOCUS&&input.keyCode<=1)rhgSetRenderActivity(input.keyCode==1);
}
static void rhgStopRenderActivity(void){
    NSLock *lock=rhgRenderActivityLock();[lock lock];rhgRenderActivityStopped=YES;
    if(rhgRenderActivityToken){id<NSObject> token=rhgRenderActivityToken;rhgRenderActivityToken=nil;[NSProcessInfo.processInfo endActivity:token];}
    [lock unlock];
}
static NSApplicationPresentationOptions rhgLogicalPresentationOptions;
static NSMenu *rhgLogicalMainMenu;
static NSRect rhgContentRect(void) {
    RHGWindowMetadata metadata=rhgMetadataSnapshot();double scale=metadata.scale;
    if(!isfinite(scale)||scale<=0)rhgFail(@"invalid-host-scale");
    return NSMakeRect(0,0,metadata.logicalWidth,metadata.logicalHeight);
}
@implementation RHGLogicalWindow
-(instancetype)initWithContentRect:(NSRect)rect styleMask:(NSWindowStyleMask)style backing:(NSBackingStoreType)backing defer:(BOOL)defer {
    (void)rect;(void)backing;(void)defer;
    self=[super init];if(self){rhgConnect();_frame=rhgContentRect();_styleMask=style;_m_isFullscreenMode=YES;_m_isActive=YES;
        _maxSize=_contentMaxSize=NSMakeSize(CGFLOAT_MAX,CGFLOAT_MAX);_resizeIncrements=_contentResizeIncrements=NSMakeSize(1,1);
        _m_monitorsCount=1;_m_windowResolution=_m_systemResolution=_frame.size;rhgWindow=self;}return self;
}
-(instancetype)initWithContentRect:(NSRect)rect styleMask:(NSWindowStyleMask)style backing:(NSBackingStoreType)backing defer:(BOOL)defer screen:(NSScreen*)screen {
    (void)screen;return [self initWithContentRect:rect styleMask:style backing:backing defer:defer];
}
-(BOOL)isKindOfClass:(Class)type {
    return type==NSWindow.class || (self.requestedClass&&[self.requestedClass isSubclassOfClass:type]) || [super isKindOfClass:type];
}
-(NSInteger)windowNumber{return rhgMetadataSnapshot().window;}
-(NSScreen*)screen{return NSScreen.mainScreen;}
-(CGFloat)backingScaleFactor{return rhgMetadataSnapshot().scale;}
-(NSRect)contentLayoutRect{return rhgContentRect();}
-(NSRect)contentRectForFrameRect:(NSRect)rect{(void)rect;return rhgContentRect();}
-(NSRect)frameRectForContentRect:(NSRect)rect{return rect;}
-(NSRect)convertRectToBacking:(NSRect)rect {CGFloat s=self.backingScaleFactor;return NSMakeRect(rect.origin.x*s,rect.origin.y*s,rect.size.width*s,rect.size.height*s);}
-(NSRect)convertRectFromBacking:(NSRect)rect {CGFloat s=self.backingScaleFactor;return NSMakeRect(rect.origin.x/s,rect.origin.y/s,rect.size.width/s,rect.size.height/s);}
-(NSPoint)convertPointToScreen:(NSPoint)point {RHGWindowMetadata m=rhgMetadataSnapshot();return NSMakePoint(point.x+m.cocoaX,point.y+m.cocoaY);}
-(NSPoint)convertPointFromScreen:(NSPoint)point {RHGWindowMetadata m=rhgMetadataSnapshot();return NSMakePoint(point.x-m.cocoaX,point.y-m.cocoaY);}
-(NSRect)convertRectToScreen:(NSRect)rect {RHGWindowMetadata m=rhgMetadataSnapshot();return NSOffsetRect(rect,m.cocoaX,m.cocoaY);}
-(NSRect)convertRectFromScreen:(NSRect)rect {RHGWindowMetadata m=rhgMetadataSnapshot();return NSOffsetRect(rect,-m.cocoaX,-m.cocoaY);}
-(void)setContentView:(NSView*)view {
    if(_contentView)objc_setAssociatedObject(_contentView,&rhgViewWindowKey,nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    _contentView=view;
    if(view){RHGWeakWindow *link=[RHGWeakWindow new];link.window=self;objc_setAssociatedObject(view,&rhgViewWindowKey,link,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        view.frame=rhgContentRect();}
}
-(void)setM_view:(NSView*)view{_m_view=view;self.contentView=view;}
-(void)setDelegate:(id)value {
    if(_delegate==value)return;NSNotificationCenter *center=NSNotificationCenter.defaultCenter;
    for(NSNotificationName name in rhgFocusDelegateNotifications())if(_delegate)[center removeObserver:_delegate name:name object:self];
    _delegate=value;
    for(NSNotificationName name in rhgFocusDelegateNotifications()){
        SEL selector=NSSelectorFromString(rhgFocusDelegateNotifications()[name]);
        if([value respondsToSelector:selector])[center addObserver:value selector:selector name:name object:self];
    }
}
-(void)setVisible:(BOOL)value{_visible=value;rhgSynchronizeLogicalFocus(self);}
-(BOOL)isVisible{return self.visible;}
-(BOOL)hasTitleBar{return (self.styleMask&NSWindowStyleMaskTitled)!=0;}
-(void)setIsVisible:(BOOL)value{self.visible=value;}
-(id)gestureEnvironment {
    // An unbacked view has no Cocoa window gesture environment. Local typed
    // keyboard/mouse forwarding is separate; no private gesture context is made.
    rhgNoGestureProvider();
    return nil;
}
-(BOOL)isKeyWindow{return self.visible&&rhgFocused;}
-(BOOL)isMainWindow{return self.visible;}
-(BOOL)canBecomeKeyWindow{return YES;}
-(BOOL)canBecomeMainWindow{return YES;}
-(BOOL)acceptsFirstResponder{return YES;}
-(BOOL)isMiniaturized{return NO;}
-(BOOL)makeFirstResponder:(NSResponder*)value{self.firstResponder=value;return YES;}
-(void)makeKeyAndOrderFront:(id)sender{(void)sender;self.visible=YES;}
-(void)orderFront:(id)sender{(void)sender;self.visible=YES;}
-(void)orderBack:(id)sender{(void)sender;self.visible=YES;}
-(void)orderOut:(id)sender{(void)sender;self.visible=NO;}
-(void)makeKeyWindow{self.visible=YES;}
-(void)makeMainWindow{self.visible=YES;}
-(void)setFrame:(NSRect)rect display:(BOOL)display{(void)rect;(void)display;_frame=rhgContentRect();}
-(void)setFrame:(NSRect)rect display:(BOOL)display animate:(BOOL)animate{(void)animate;[self setFrame:rect display:display];}
-(void)setFrameOrigin:(NSPoint)point{(void)point;}
-(void)setContentSize:(NSSize)size{(void)size;self.contentView.frame=rhgContentRect();}
// AppKit accepts a name, but only Ready owns placement and persists the frame.
-(BOOL)setFrameAutosaveName:(NSString *)name { _logicalAutosaveName=[name copy]; return YES; }
-(NSString*)frameAutosaveName { return _logicalAutosaveName; }
-(void)center{}
-(void)display{}
-(void)displayIfNeeded{}
-(void)update{}
-(void)invalidateCursorRectsForView:(NSView*)view{(void)view;}
-(void)enableCursorRects{}
-(void)disableCursorRects{}
-(void)toggleFullScreen:(id)sender{(void)sender;self.m_isFullscreenMode=YES;}
-(void)toggleWindowFullscreen:(BOOL)value{(void)value;self.m_isFullscreenMode=YES;}
-(void)toggleWindowBorder:(BOOL)value{(void)value;}
-(void)WaitForCompletion:(BOOL)value{(void)value;}
-(void)close{rhgStopRenderActivity();self.visible=NO;self.contentView=nil;if(rhgWindow==self)rhgWindow=nil;}
-(void)performClose:(id)sender{(void)sender;[self close];}
-(id)touchBar{return nil;}
-(id)makeTouchBar{return nil;}
-(void)setTouchBar:(id)value{(void)value;}
-(void)doesNotRecognizeSelector:(SEL)selector{rhgFailSelector(@"unsupported-window-selector",self.requestedClass?:NSWindow.class,selector);}
@end
static void rhgSynchronizeLogicalFocus(RHGLogicalWindow *window){
    if(!window)return;BOOL focused=window.visible&&rhgFocused;window.m_isActive=focused;
    // A logical window still has Cocoa focus semantics. In particular native
    // GameView wheel consumers gate on their controller's key-window callback.
    // Direct key/mouse delivery can otherwise appear healthy while wheel input
    // is discarded. Emit only edges and only for this owned logical window.
    if(window.notifiedKey!=focused){window.notifiedKey=focused;[NSNotificationCenter.defaultCenter postNotificationName:focused?NSWindowDidBecomeKeyNotification:NSWindowDidResignKeyNotification object:window];}
    // The logical main window remains the visible main window while Ready is
    // inactive/overlayed; only key status follows authenticated host focus.
    if(window.notifiedMain!=window.visible){window.notifiedMain=window.visible;[NSNotificationCenter.defaultCenter postNotificationName:window.visible?NSWindowDidBecomeMainNotification:NSWindowDidResignMainNotification object:window];}
}

static id rhgAllocateWindow(id type,SEL selector,NSZone *zone) __attribute__((ns_returns_retained));
static id rhgAllocateWindow(id type,SEL selector,NSZone *zone) {
    (void)selector;
    if(type!=NSWindow.class && ![NSStringFromClass(type) isEqualToString:@"GameWindow"] &&
       ![NSStringFromClass(type) isEqualToString:@"RHGFixtureWindow"])rhgFailSelector(@"unsupported-window-subclass",type,selector);
    if(++rhgWindowCount!=1)rhgFail(@"multiple-game-windows");
    RHGLogicalWindow *window=[RHGLogicalWindow allocWithZone:zone];window.requestedClass=type;return window;
}
static id rhgAllocateWindowSimple(id type,SEL selector) __attribute__((ns_returns_retained));
static id rhgAllocateWindowSimple(id type,SEL selector){return rhgAllocateWindow(type,selector,NULL);}
static id rhgApplicationWindows(id app,SEL selector){if(!RHG_MAIN_CALLER())return ((id(*)(id,SEL))rhgOriginal(app,selector))(app,selector);id window=rhgGuestWindow();return window?@[window]:@[];}
static id rhgApplicationWindow(id app,SEL selector){if(!RHG_MAIN_CALLER())return ((id(*)(id,SEL))rhgOriginal(app,selector))(app,selector);return rhgGuestVisible()&&(selector!=@selector(keyWindow)||rhgFocused)?rhgGuestWindow():nil;}
static BOOL rhgApplicationActive(id app,SEL selector){if(!RHG_MAIN_CALLER())return ((BOOL(*)(id,SEL))rhgOriginal(app,selector))(app,selector);return rhgGuestVisible()&&rhgFocused;}
static NSApplicationPresentationOptions rhgPresentationOptions(id app,SEL selector){if(!RHG_MAIN_CALLER())return ((NSApplicationPresentationOptions(*)(id,SEL))rhgOriginal(app,selector))(app,selector);return rhgLogicalPresentationOptions;}
static void rhgSetPresentationOptions(id app,SEL selector,NSApplicationPresentationOptions options){(void)app;(void)selector;rhgLogicalPresentationOptions=options;}
static id rhgMainMenu(id app,SEL selector){if(!RHG_MAIN_CALLER())return ((id(*)(id,SEL))rhgOriginal(app,selector))(app,selector);return rhgLogicalMainMenu;}
static void rhgSetMainMenu(id app,SEL selector,NSMenu *menu) {
    // AppKit wires the actual menu as part of decoding a storyboard. Pair its
    // getter and setter even when the game presents no menu of its own.
    if(!RHG_MAIN_CALLER())((void(*)(id,SEL,id))rhgOriginal(app,selector))(app,selector,menu);
    rhgLogicalMainMenu=menu;
}
static void rhgSuppressActivation(id app,SEL selector,BOOL flag){(void)app;(void)selector;(void)flag;}
static void rhgSuppressApplicationAction(id app,SEL selector){(void)app;(void)selector;}
static void rhgSuppressApplicationSender(id app,SEL selector,id sender){(void)app;(void)selector;(void)sender;}
static void rhgUpdateWindows(id app,SEL selector){
    (void)app;(void)selector;
    if(rhgCocoaWindow)[rhgCocoaWindow.contentView displayIfNeeded];else [rhgWindow update];
}
static BOOL rhgGameWindowVisible(id type,SEL selector){(void)type;(void)selector;return rhgWindow.visible;}
static void rhgSetGameWindowVisible(id type,SEL selector,BOOL value){(void)type;(void)selector;rhgWindow.visible=value;}
static CGFloat rhgTitlebarHeight(id type,SEL selector){(void)type;(void)selector;return 0;}
static _Thread_local BOOL rhgSettingBackgroundPolicy;
static BOOL rhgBackgroundActivationPolicy(id app,SEL selector,NSApplicationActivationPolicy requested){
    (void)requested;
    if([app activationPolicy]==NSApplicationActivationPolicyAccessory)return YES;
    if(rhgSettingBackgroundPolicy)return NO;
    rhgSettingBackgroundPolicy=YES;
    (void)((BOOL(*)(id,SEL,NSApplicationActivationPolicy))rhgOriginal(app,selector))(app,selector,NSApplicationActivationPolicyAccessory);
    rhgSettingBackgroundPolicy=NO;
    return [app activationPolicy]==NSApplicationActivationPolicyAccessory;
}
static void rhgDeferBackgroundPolicy(void){static dispatch_once_t once;dispatch_once(&once,^{
    dispatch_async(dispatch_get_main_queue(),^{if(NSApp)rhgBackgroundActivationPolicy(NSApp,@selector(setActivationPolicy:),NSApplicationActivationPolicyAccessory);});
});}
static id rhgSharedBackgroundApplication(id type,SEL selector){
    id app=((id(*)(id,SEL))rhgOriginal(type,selector))(type,selector);
    if(!rhgBackgroundActivationPolicy(app,@selector(setActivationPolicy:),NSApplicationActivationPolicyAccessory))rhgDeferBackgroundPolicy();
    return app;
}
static void rhgFinishBackgroundLaunching(id app,SEL selector){
    ((void(*)(id,SEL))rhgOriginal(app,selector))(app,selector);
    if(!rhgBackgroundActivationPolicy(app,@selector(setActivationPolicy:),NSApplicationActivationPolicyAccessory))rhgDeferBackgroundPolicy();
}
static id rhgNoTouchBar(id object,SEL selector){(void)object;(void)selector;return nil;}
static void rhgNoTouchBarSetter(id object,SEL selector,id value){(void)object;(void)selector;(void)value;}
static BOOL rhgTouchBarMenuDisabled(id object,SEL selector){(void)object;(void)selector;return NO;}
static void rhgDisableTouchBarMenu(id object,SEL selector,BOOL value){(void)object;(void)selector;(void)value;}
static id rhgWindowByNumber(id app,SEL selector,NSInteger number){if(!RHG_MAIN_CALLER())return ((id(*)(id,SEL,NSInteger))rhgOriginal(app,selector))(app,selector,number);return number==(NSInteger)rhgMetadataSnapshot().window?rhgGuestWindow():nil;}
static id rhgViewWindow(NSView *view,SEL selector) {
    for(NSView *v=view;v;v=v.superview){RHGWeakWindow *link=objc_getAssociatedObject(v,&rhgViewWindowKey);if(link.window)return link.window;}
    return ((id(*)(id,SEL))rhgOriginalViewWindow)(view,selector);
}
static void rhgReplace(Class type,SEL selector,IMP replacement) {
    Method method=class_getInstanceMethod(type,selector);if(!method)rhgFail(@"missing-window-api");
    if(!class_addMethod(type,selector,replacement,method_getTypeEncoding(method)))method_setImplementation(class_getInstanceMethod(type,selector),replacement);
}
static void rhgInstallWindows(void) {
    rhgReplace(NSWindow.class,@selector(orderWindow:relativeTo:),(IMP)rhgCocoaOrder);
    rhgReplace(NSWindow.class,@selector(makeKeyAndOrderFront:),(IMP)rhgCocoaFront);
    rhgReplace(NSWindow.class,@selector(orderFront:),(IMP)rhgCocoaFront);
    rhgReplace(NSWindow.class,@selector(orderFrontRegardless),(IMP)rhgCocoaFrontRegardless);
    rhgReplace(NSWindow.class,@selector(orderBack:),(IMP)rhgCocoaFront);
    rhgReplace(NSWindow.class,@selector(orderOut:),(IMP)rhgCocoaOut);
    rhgHook(NSWindow.class,@selector(isVisible),(IMP)rhgCocoaIsVisible);
    rhgHook(NSWindow.class,@selector(isMainWindow),(IMP)rhgCocoaIsVisible);
    rhgHook(NSWindow.class,@selector(isKeyWindow),(IMP)rhgCocoaIsVisible);
    rhgHook(NSWindow.class,@selector(occlusionState),(IMP)rhgCocoaOcclusion);
    Class meta=object_getClass(NSWindow.class);
    rhgReplace(meta,@selector(allocWithZone:),(IMP)rhgAllocateWindow);rhgReplace(meta,@selector(alloc),(IMP)rhgAllocateWindowSimple);
    rhgHook(NSApplication.class,@selector(windows),(IMP)rhgApplicationWindows);
    rhgHook(NSApplication.class,@selector(orderedWindows),(IMP)rhgApplicationWindows);
    rhgHook(NSApplication.class,@selector(mainWindow),(IMP)rhgApplicationWindow);
    rhgHook(NSApplication.class,@selector(keyWindow),(IMP)rhgApplicationWindow);
    rhgHook(NSApplication.class,@selector(windowWithWindowNumber:),(IMP)rhgWindowByNumber);
    rhgHook(NSApplication.class,@selector(isActive),(IMP)rhgApplicationActive);
    // Ready owns the physical menu bar and display presentation policy. Keep
    // public guest hints observable without installing guest menu resources.
    rhgHook(NSApplication.class,@selector(presentationOptions),(IMP)rhgPresentationOptions);
    rhgReplace(NSApplication.class,@selector(setPresentationOptions:),(IMP)rhgSetPresentationOptions);
    rhgHook(NSApplication.class,@selector(mainMenu),(IMP)rhgMainMenu);
    rhgHook(NSApplication.class,@selector(setMainMenu:),(IMP)rhgSetMainMenu);
    rhgReplace(NSApplication.class,@selector(activateIgnoringOtherApps:),(IMP)rhgSuppressActivation);
    rhgReplace(NSApplication.class,@selector(activate),(IMP)rhgSuppressApplicationAction);
    rhgReplace(NSApplication.class,@selector(deactivate),(IMP)rhgSuppressApplicationAction);
    rhgReplace(NSApplication.class,@selector(unhideWithoutActivation),(IMP)rhgSuppressApplicationAction);
    rhgReplace(NSApplication.class,@selector(unhide:),(IMP)rhgSuppressApplicationSender);
    rhgReplace(NSApplication.class,@selector(updateWindows),(IMP)rhgUpdateWindows);
    rhgHook(NSApplication.class,@selector(setActivationPolicy:),(IMP)rhgBackgroundActivationPolicy);
    rhgHook(object_getClass(NSApplication.class),@selector(sharedApplication),(IMP)rhgSharedBackgroundApplication);
    rhgHook(NSApplication.class,@selector(finishLaunching),(IMP)rhgFinishBackgroundLaunching);
    rhgReplace(NSResponder.class,@selector(touchBar),(IMP)rhgNoTouchBar);
    rhgReplace(NSResponder.class,@selector(makeTouchBar),(IMP)rhgNoTouchBar);
    rhgReplace(NSResponder.class,@selector(setTouchBar:),(IMP)rhgNoTouchBarSetter);
    rhgReplace(NSApplication.class,@selector(isAutomaticCustomizeTouchBarMenuItemEnabled),(IMP)rhgTouchBarMenuDisabled);
    rhgReplace(NSApplication.class,@selector(setAutomaticCustomizeTouchBarMenuItemEnabled:),(IMP)rhgDisableTouchBarMenu);
    rhgReplace(object_getClass(NSTouchBar.class),@selector(isAutomaticCustomizeTouchBarMenuItemEnabled),(IMP)rhgTouchBarMenuDisabled);
    rhgReplace(object_getClass(NSTouchBar.class),@selector(setAutomaticCustomizeTouchBarMenuItemEnabled:),(IMP)rhgDisableTouchBarMenu);
    Class game=objc_getClass("GameWindow");
    if(game){Class gameMeta=object_getClass(game);rhgReplace(gameMeta,NSSelectorFromString(@"isWindowVisible"),(IMP)rhgGameWindowVisible);
        rhgReplace(gameMeta,NSSelectorFromString(@"setIsWindowVisible:"),(IMP)rhgSetGameWindowVisible);
        rhgReplace(gameMeta,NSSelectorFromString(@"titlebarHeight"),(IMP)rhgTitlebarHeight);}
    Method window=class_getInstanceMethod(NSView.class,@selector(window));if(!window)rhgFail(@"missing-view-window-api");
    rhgOriginalViewWindow=method_setImplementation(window,(IMP)rhgViewWindow);
    if(NSApp)rhgBackgroundActivationPolicy(NSApp,@selector(setActivationPolicy:),NSApplicationActivationPolicyAccessory);
}

// ACQUIRE has an independent serialized receive lane: a drawable-pool wait
// must not hold the PRESENT/control/POLL transaction or consume its reply.
static mach_port_t rhgPeer,rhgReceive,rhgAcquireReceive;
static uint8_t rhgNonce[RHG_NONCE_BYTES];
static _Atomic uint64_t rhgRequestID;
static pthread_mutex_t rhgRPCLock=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t rhgAcquireRPCLock=PTHREAD_MUTEX_INITIALIZER;
static dispatch_semaphore_t rhgFrameAvailable;
@class RHGDrawable;
static pthread_mutex_t rhgAcquisitionLock=PTHREAD_MUTEX_INITIALIZER;
static NSLock *rhgRenderLock;
static NSMutableArray<RHGDrawable*> *rhgOutstandingFrames;
static BOOL rhgPresentWorkerScheduled;
static uint32_t rhgFrameDepth;
static uint64_t rhgConfigurationGeneration,rhgNextExpectedFrameID;
static NSRecursiveLock *rhgHookLock;
static NSMutableDictionary *rhgOriginals;
static __weak CAMetalLayer *rhgGameLayer;
static uint64_t rhgFrames;
static _Atomic int rhgTraceOutputFD=-1;
static void rhgTracePrepareOutput(void){
    if(!rhgRemoteTraceEnabled())return;
    static dispatch_once_t once;
    dispatch_once(&once,^{
        // Capture the inherited diagnostic stream before guest startup can
        // freopen(stderr). No path or additional IPC endpoint is accepted.
        int fd=fcntl(STDERR_FILENO,F_DUPFD_CLOEXEC,3);
        if(fd>=0){(void)fcntl(fd,F_SETNOSIGPIPE,1);atomic_store(&rhgTraceOutputFD,fd);}
    });
}
static void rhgTraceWriteLine(int fd,NSData *line){
    const uint8_t *bytes=line.bytes;size_t offset=0;
    while(offset<line.length){
        ssize_t count=write(fd,bytes+offset,line.length-offset);
        if(count<0&&errno==EINTR)continue;
        if(count<=0)return;
        offset+=(size_t)count;
    }
}
static dispatch_queue_t rhgPresentationWorker(void){
    static dispatch_queue_t queue;static dispatch_once_t once;
    dispatch_once(&once,^{queue=dispatch_queue_create("app.ready.hosted.present",dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,QOS_CLASS_USER_INTERACTIVE,0));});return queue;
}
static dispatch_queue_t rhgGPUCompletionWorker(void){
    static dispatch_queue_t queue;static dispatch_once_t once;
    // A short GPU fence notification must not wait behind a synchronous host
    // PRESENT/ACK. This is a CPU dispatch queue, not another Metal command queue.
    dispatch_once(&once,^{queue=dispatch_queue_create("app.ready.hosted.gpu-completion",dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,QOS_CLASS_USER_INTERACTIVE,0));});return queue;
}
static BOOL rhgConfigured;
static uint32_t rhgConfiguredWidth,rhgConfiguredHeight,rhgConfiguredFormat;
static uint32_t rhgConfiguredDisplaySync;
static uint64_t rhgConfiguredDevice;
static _Atomic uint32_t rhgVirtualHideCount;
static _Atomic bool rhgVirtualHiddenUntilMove;
static char rhgInputKey;
// A coherent cached snapshot: a getter never performs IPC or reads the anchored
// physical cursor. Framework callers retain AppKit's original implementation.
static os_unfair_lock rhgPointerLocationLock=OS_UNFAIR_LOCK_INIT;
static NSPoint rhgPointerScreenLocation;
static _Thread_local BOOL rhgRestoringOverlayFocus;
static _Atomic unsigned rhgTraceMoveEvents,rhgTraceGameReads,rhgTraceFrameworkReads;
static BOOL rhgPointerTraceEnabled(void){static BOOL enabled;static dispatch_once_t once;dispatch_once(&once,^{const char*v=getenv("RHG_INPUT_TRACE");enabled=v&&strcmp(v,"1")==0;});return enabled;}
static BOOL rhgTakePointerTrace(_Atomic unsigned*budget){unsigned n=atomic_load(budget);while(n){if(atomic_compare_exchange_weak(budget,&n,n-1))return YES;}return NO;}
static NSPoint rhgMouseLocation(id type,SEL selector) {
    BOOL game=RHG_MAIN_CALLER();
    BOOL trace=rhgPointerTraceEnabled()&&rhgTakePointerTrace(game?&rhgTraceGameReads:&rhgTraceFrameworkReads);
    if(!game&&!trace)return ((NSPoint(*)(id,SEL))rhgOriginal(type,selector))(type,selector);
    if(game)rhgConnect();os_unfair_lock_lock(&rhgPointerLocationLock);
    NSPoint cached=rhgPointerScreenLocation;os_unfair_lock_unlock(&rhgPointerLocationLock);
    NSPoint point=game?cached:((NSPoint(*)(id,SEL))rhgOriginal(type,selector))(type,selector);
    if(trace){
        Dl_info info={0};dladdr(__builtin_extract_return_addr(__builtin_return_address(0)),&info);
        const char*base=info.dli_fname?strrchr(info.dli_fname,'/'):NULL;base=base?base+1:info.dli_fname;
        NSDictionary*row=@{@"type":@"guest-pointer-read",@"caller":rhgSafeMetadata(base)?:@"unavailable",@"virtual":@(game),@"x":@(point.x),@"y":@(point.y),@"cachedX":@(cached.x),@"cachedY":@(cached.y)};
        NSData*data=[NSJSONSerialization dataWithJSONObject:row options:0 error:nil];if(data){fwrite(data.bytes,1,data.length,stderr);fputc('\n',stderr);}
    }return point;
}

static BOOL rhgFormat(uint64_t format) {
    return format==MTLPixelFormatBGRA8Unorm || format==MTLPixelFormatBGRA8Unorm_sRGB ||
        format==MTLPixelFormatRGBA16Float || format==MTLPixelFormatBGRA10_XR || format==MTLPixelFormatBGRA10_XR_sRGB ||
        format==MTLPixelFormatBGR10_XR || format==MTLPixelFormatBGR10_XR_sRGB;
}
static void rhgMetadataFromReply(RHGReply reply) {
    if(!reply.window || !reply.width || !reply.height || reply.width>8192 || reply.height>8192 ||
       (uint64_t)reply.width*reply.height>33554432 || !rhgFormat(reply.pixelFormat) || !reply.deviceRegistryID ||
       !isfinite(reply.backingScale) || reply.backingScale<=0 || reply.backingScale>8 ||
       !isfinite(reply.logicalWidth)||!isfinite(reply.logicalHeight)||reply.logicalWidth<=0||reply.logicalHeight<=0||reply.logicalWidth>16384||reply.logicalHeight>16384||
       !isfinite(reply.quartzOriginX)||!isfinite(reply.quartzOriginY)||!isfinite(reply.cocoaOriginX)||!isfinite(reply.cocoaOriginY))rhgFail(@"invalid-host-metadata");
    os_unfair_lock_lock(&rhgMetadataLock);
    if(rhgMetadata.window && (reply.window!=rhgMetadata.window || reply.deviceRegistryID!=rhgMetadata.deviceRegistryID)){os_unfair_lock_unlock(&rhgMetadataLock);rhgFail(@"host-identity-changed");}
    if(reply.requestID>=rhgMetadataRequestID){
        rhgMetadata=(RHGWindowMetadata){reply.window,reply.width,reply.height,reply.pixelFormat,reply.deviceRegistryID,reply.backingScale,reply.logicalWidth,reply.logicalHeight,reply.quartzOriginX,reply.quartzOriginY,reply.cocoaOriginX,reply.cocoaOriginY};
        rhgMetadataRequestID=reply.requestID;
    }
    os_unfair_lock_unlock(&rhgMetadataLock);
}
static uint64_t rhgNextRequestID(void){
    uint64_t value=atomic_load_explicit(&rhgRequestID,memory_order_relaxed);
    for(;;){if(value==UINT64_MAX)rhgFail(@"request-sequence-exhausted");if(atomic_compare_exchange_weak_explicit(&rhgRequestID,&value,value+1,memory_order_relaxed,memory_order_relaxed))return value+1;}
}
static void rhgCheckHost(RHGReplyResult result,NSString *broken) {
    if(result==RHGReplyArrived)return;
    rhgFail(result==RHGReplyHostDead?@"host-died":result==RHGReplyExpired?@"host-reply-deadline":
        result==RHGReplyDropped?@"host-rejected-request":broken);
}
static RHGReply rhgReceiveLocked(uint32_t operation,uint64_t requestID,uint64_t begun,pthread_mutex_t *lock,mach_port_t receive) {
    RHGReplyReceive received={0};
    rhgCheckHost(RHGAwaitReply(&received.message.h,sizeof received,receive,rhgPeer,operation,begun,
        RHG_REPLY_STEP_MS,RHG_REPLY_TOTAL_MS),@"host-receive-failed");
    RHGReply reply=received.message;
    if(reply.h.msgh_size==sizeof reply&&reply.magic==RHG_MAGIC&&reply.version==RHG_VERSION&&reply.op==operation&&reply.requestID==requestID&&reply.status==RHG_STOPPED)rhgStopRenderActivity();
    if(reply.h.msgh_size!=sizeof reply || reply.magic!=RHG_MAGIC || reply.version!=RHG_VERSION ||
       reply.op!=operation || reply.requestID!=requestID || reply.eventCount>RHG_MAX_EVENTS ||
       (reply.status!=RHG_OK && !(operation>=RHG_POINTER_ASSOCIATE&&operation<=RHG_POINTER_CURSOR))) {
        mach_msg_destroy(&received.message.h);rhgFail(@"host-rejected-request");
    }
    BOOL hasDescriptor=(reply.h.msgh_bits&MACH_MSGH_BITS_COMPLEX)!=0;
    if(operation==RHG_ACQUIRE) {
        if(!hasDescriptor || reply.body.msgh_descriptor_count!=1 || reply.port.type!=MACH_MSG_PORT_DESCRIPTOR ||
           reply.port.name==MACH_PORT_NULL || reply.port.disposition!=MACH_MSG_TYPE_PORT_SEND) {
            mach_msg_destroy(&received.message.h);rhgFail(@"invalid-host-surface-descriptor");
        }
    } else if(hasDescriptor) {mach_msg_destroy(&received.message.h);rhgFail(@"unexpected-host-descriptor");}
    if(reply.status==RHG_OK){
        if(rhgRemoteLayerMode()&&reply.framesInFlight!=0)rhgFail(@"invalid-remote-frame-depth-ack");
        if(!rhgRemoteLayerMode()&&(reply.framesInFlight<1||reply.framesInFlight>RHG_MAX_FRAMES_IN_FLIGHT||!reply.configurationGeneration||(operation!=RHG_HELLO&&reply.framesInFlight!=rhgFrameDepth)))rhgFail(@"invalid-render-capability-ack");
        if(reply.pointerHideCount>1024||reply.pointerAssociated>1||reply.pointerCaptured>1||reply.pointerHiddenUntilMove>1)rhgFail(@"invalid-virtual-pointer-reply");
        if(!isfinite(reply.pointerX)||!isfinite(reply.pointerY)||reply.pointerX<0||reply.pointerX>1||reply.pointerY<0||reply.pointerY>1||
           !isfinite(reply.logicalWidth)||!isfinite(reply.logicalHeight)||reply.logicalWidth<=0||reply.logicalHeight<=0||reply.logicalWidth>16384||reply.logicalHeight>16384||
           !isfinite(reply.cocoaOriginX)||!isfinite(reply.cocoaOriginY))rhgFail(@"invalid-virtual-pointer-position");
        rhgMetadataFromReply(reply);
        // An asynchronous ACQUIRE may return after newer control/POLL state.
        // Its surface metadata is useful, but it must not rewind the pointer.
        if(operation!=RHG_ACQUIRE){
        // Same coordinate space as logicalWindow.convertPointToScreen:. Host
        // normalized y is top-down; NSEvent.mouseLocation is Cocoa bottom-up.
        NSPoint point=NSMakePoint(reply.cocoaOriginX+reply.pointerX*reply.logicalWidth,
            reply.cocoaOriginY+(1-reply.pointerY)*reply.logicalHeight);
        os_unfair_lock_lock(&rhgPointerLocationLock);rhgPointerScreenLocation=point;os_unfair_lock_unlock(&rhgPointerLocationLock);
        atomic_store(&rhgVirtualHideCount,reply.pointerHideCount);atomic_store(&rhgVirtualHiddenUntilMove,reply.pointerHiddenUntilMove!=0);
        }
    }
    pthread_mutex_unlock(lock);
    return reply;
}
static RHGReply rhgExchangeLocked(uint32_t operation,RHGRequest fields,pthread_mutex_t *lock,mach_port_t receive) {
    RHGRequest request=fields;
    request.h=(mach_msg_header_t){.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_size=sizeof request,.msgh_remote_port=rhgPeer,.msgh_local_port=receive};
    request.magic=RHG_MAGIC;request.version=RHG_VERSION;request.op=operation;request.requestID=rhgNextRequestID();
    memcpy(request.nonce,rhgNonce,sizeof rhgNonce);
    const uint64_t begun=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    rhgCheckHost(RHGSendRequest(&request.h,rhgPeer,begun,RHG_REPLY_TOTAL_MS),@"host-send-failed");
    return rhgReceiveLocked(operation,request.requestID,begun,lock,receive);
}
static RHGReply rhgExchange(uint32_t operation,RHGRequest fields) {
    BOOL acquire=operation==RHG_ACQUIRE;
    pthread_mutex_t *lock=acquire?&rhgAcquireRPCLock:&rhgRPCLock;mach_port_t receive=acquire?rhgAcquireReceive:rhgReceive;
    pthread_mutex_lock(lock);return rhgExchangeLocked(operation,fields,lock,receive);
}
static BOOL rhgTryPoll(RHGReply *reply) {
    // A timer-driven input poll must not queue ahead of pending rendering RPCs.
    // PRESENT/control/POLL share one strictly serialized reply port; ACQUIRE
    // owns its independent receive lane.
    if(pthread_mutex_trylock(&rhgRPCLock)!=0)return NO;
    *reply=rhgExchangeLocked(RHG_POLL,(RHGRequest){0},&rhgRPCLock,rhgReceive);return YES;
}
static int rhgHex(unsigned char value) {
    if(value>='0'&&value<='9')return value-'0';if(value>='a'&&value<='f')return value-'a'+10;return -1;
}
static BOOL rhgReadEventInput(id event,RHGInput *input){NSData *data=objc_getAssociatedObject(event,&rhgInputKey);if(data.length!=sizeof *input)return NO;memcpy(input,data.bytes,sizeof *input);return YES;}
static IMP rhgOriginal(id object,SEL selector);
static void rhgHook(Class type,SEL selector,IMP hook);
static BOOL rhgRunningApplicationActive(NSRunningApplication *app,SEL selector){
    if(RHG_MAIN_CALLER()&&app.processIdentifier==getpid())return rhgGuestVisible()&&rhgFocused;
    return ((BOOL(*)(id,SEL))rhgOriginal(app,selector))(app,selector);
}
static BOOL rhgRunningApplicationActivate(NSRunningApplication *app,SEL selector,NSApplicationActivationOptions options){(void)selector;(void)options;return app.processIdentifier==getpid();}
static BOOL rhgRunningApplicationActivateFrom(NSRunningApplication *app,SEL selector,id source,NSApplicationActivationOptions options){(void)source;return rhgRunningApplicationActivate(app,selector,options);}
static BOOL rhgRunningApplicationUnhide(NSRunningApplication *app,SEL selector){(void)selector;return app.processIdentifier==getpid();}
static CGFloat rhgEventDelta(id event,SEL selector){RHGInput input;if(rhgReadEventInput(event,&input)){
    BOOL x=selector==@selector(deltaX)||selector==@selector(scrollingDeltaX);
    BOOL scroll=input.type==RHG_SCROLL&&(selector==@selector(scrollingDeltaX)||selector==@selector(scrollingDeltaY));
    return scroll?(x?input.scrollingDeltaX:input.scrollingDeltaY):(x?input.deltaX:input.deltaY);
 }return ((CGFloat(*)(id,SEL))rhgOriginal(event,selector))(event,selector);}
static BOOL rhgEventScrollBool(id event,SEL selector){RHGInput input;if(rhgReadEventInput(event,&input)&&input.type==RHG_SCROLL)return selector==@selector(hasPreciseScrollingDeltas)?input.scrollPrecise:input.scrollInverted;return ((BOOL(*)(id,SEL))rhgOriginal(event,selector))(event,selector);}
static NSEventPhase rhgEventScrollPhase(id event,SEL selector){RHGInput input;if(rhgReadEventInput(event,&input)&&input.type==RHG_SCROLL)return (NSEventPhase)(selector==@selector(phase)?input.scrollPhase:input.scrollMomentumPhase);return ((NSEventPhase(*)(id,SEL))rhgOriginal(event,selector))(event,selector);}
static RHGInput rhgHeldKeys[256],rhgHeldButtons[32],rhgLastScroll;
static BOOL rhgKeyHeld[256],rhgButtonHeld[32],rhgScrollActive;
static uint64_t rhgHeldModifiers;
static RHGInput rhgHeldFlags[256];static BOOL rhgFlagHeld[256];
static void rhgDeliverInput(RHGInput input);
static __weak NSResponder *rhgLatchedScrollTarget;
static BOOL rhgScrollOverride(NSResponder *responder){
    if(!responder || ![responder respondsToSelector:@selector(scrollWheel:)])return NO;
    IMP method=[responder methodForSelector:@selector(scrollWheel:)];
    return method!=class_getMethodImplementation(NSResponder.class,@selector(scrollWheel:)) && method!=class_getMethodImplementation(NSView.class,@selector(scrollWheel:));
}
static NSView *rhgScrollHit(NSView *view,NSPoint point,unsigned depth,unsigned *visited){
    if(!view||depth>32||++*visited>1024||view.isHidden)return nil;
    if(!NSPointInRect(point,view.bounds))return nil;
    for(NSView *child in view.subviews.reverseObjectEnumerator){NSPoint local=[child convertPoint:point fromView:view];NSView *hit=rhgScrollHit(child,local,depth+1,visited);if(hit)return hit;}
    return view;
}
static NSResponder *rhgScrollResponder(RHGLogicalWindow *window,RHGInput input){
    BOOL gesture=(input.scrollPhase!=NSEventPhaseNone || input.scrollMomentumPhase!=NSEventPhaseNone);
    if(gesture && !(input.scrollPhase&(NSEventPhaseBegan|NSEventPhaseMayBegin)) && rhgLatchedScrollTarget)return rhgLatchedScrollTarget;
    NSView *root=window.contentView;NSRect bounds=root.bounds;
    NSPoint point=NSMakePoint(NSMinX(bounds)+input.x*bounds.size.width,NSMinY(bounds)+(root.isFlipped?input.y:1-input.y)*bounds.size.height);
    unsigned visited=0;NSView *hit=rhgScrollHit(root,point,0,&visited);NSResponder *target=nil;
    for(NSView *view=hit;view;view=view.superview)if(rhgScrollOverride(view)){target=view;break;}
    if(!target&&rhgScrollOverride(window.m_view))target=window.m_view;
    if(!target&&rhgScrollOverride(root))target=root;
    if(!target&&rhgScrollOverride(window.firstResponder))target=window.firstResponder;
    if(!target)target=hit?:root;
    if(gesture)rhgLatchedScrollTarget=target;
    static BOOL reported=NO;
    if(!reported&&target){reported=YES;NSDictionary *route=@{@"type":@"hosted-input-route",@"selector":@"scrollWheel:",@"targetClass":NSStringFromClass(object_getClass(target))?:@"unavailable",@"customHandler":@(rhgScrollOverride(target)),@"keyboardResponderUsed":@(target==window.firstResponder)};NSData *line=[NSJSONSerialization dataWithJSONObject:route options:0 error:nil];if(line){fwrite(line.bytes,1,line.length,stderr);fputc('\n',stderr);fflush(stderr);}}
    return target;
}

static NSPoint rhgEventLocation(id event,SEL selector){RHGInput input;if(rhgReadEventInput(event,&input))return NSMakePoint(input.x,input.y);return ((NSPoint(*)(id,SEL))rhgOriginal(event,selector))(event,selector);}
static id rhgEventWindow(id event,SEL selector){RHGInput input;if(rhgReadEventInput(event,&input))return rhgGuestWindow();return ((id(*)(id,SEL))rhgOriginal(event,selector))(event,selector);}
static NSInteger rhgEventWindowNumber(id event,SEL selector){RHGInput input;if(rhgReadEventInput(event,&input))return rhgMetadataSnapshot().window;return ((NSInteger(*)(id,SEL))rhgOriginal(event,selector))(event,selector);}
static void rhgDeliverInput(RHGInput input) {
    if(input.type==RHG_OVERLAY_STATE){rhgReceiveOverlayState(input);return;}
    if(input.type==RHG_OVERLAY_ANIMATE){rhgReceiveOverlayAnimation(input);return;}
    RHGLogicalWindow *window=rhgWindow;NSWindow *cocoa=rhgCocoaWindow;if(!window&&!cocoa)return;
    if(input.type==RHG_FOCUS){
        if(!input.keyCode){
            for(unsigned key=0;key<256;key++)if(rhgKeyHeld[key]){RHGInput up=rhgHeldKeys[key];up.type=RHG_KEY_UP;up.repeat=0;up.modifiers=0;up.timestamp=input.timestamp;rhgDeliverInput(up);}
            for(unsigned button=0;button<32;button++)if(rhgButtonHeld[button]){RHGInput up=rhgHeldButtons[button];up.type=RHG_MOUSE_UP;up.modifiers=0;up.timestamp=input.timestamp;rhgDeliverInput(up);}
            if(rhgHeldModifiers){BOOL held[256];memcpy(held,rhgFlagHeld,sizeof held);memset(rhgFlagHeld,0,sizeof rhgFlagHeld);for(unsigned key=0;key<256;key++)if(held[key]){RHGInput flags=rhgHeldFlags[key];flags.modifiers=0;flags.timestamp=input.timestamp;rhgDeliverInput(flags);}rhgHeldModifiers=0;}
            if(rhgScrollActive){RHGInput end=rhgLastScroll;end.scrollPhase=NSEventPhaseCancelled;end.scrollMomentumPhase=NSEventPhaseEnded;end.scrollCGPhase=kCGScrollPhaseCancelled;end.scrollCGMomentumPhase=kCGMomentumScrollPhaseEnd;end.deltaX=end.deltaY=end.scrollingDeltaX=end.scrollingDeltaY=end.scrollFixedX=end.scrollFixedY=0;end.scrollLineX=end.scrollLineY=end.scrollPointX=end.scrollPointY=0;end.timestamp=input.timestamp;rhgDeliverInput(end);rhgScrollActive=NO;}
        }
        if(!input.keyCode)rhgLatchedScrollTarget=nil;
        BOOL priorFocus=rhgFocused;rhgFocused=input.keyCode!=0;
        if(cocoa&&rhgCocoaVisible&&priorFocus!=rhgFocused)rhgCocoaFocus(cocoa,rhgFocused);
        BOOL restore=input.keyCode==1&&input.button==1&&input.modifiers!=0;
        BOOL previous=rhgRestoringOverlayFocus;rhgRestoringOverlayFocus=restore;
        rhgSynchronizeLogicalFocus(window);rhgRestoringOverlayFocus=previous;
        if(restore){(void)rhgExchange(RHG_POINTER_RESTORE,(RHGRequest){.frameID=input.modifiers});if(rhgPointerTraceEnabled()){atomic_store(&rhgTraceMoveEvents,8);atomic_store(&rhgTraceGameReads,2);atomic_store(&rhgTraceFrameworkReads,2);}}
        return;
    }
    // Cocoa routes wheel events to the view under the pointer (latched for a
    // gesture), not the keyboard first responder. An inherited NSResponder
    // scrollWheel: can silently drop the event in our deliberately unbacked tree.
    NSResponder *target=cocoa ? cocoa : input.type==RHG_SCROLL?rhgScrollResponder(window,input):(window.firstResponder ?: window.contentView);
    if(!target)return;
    if(input.type==RHG_MOUSE_MOVE&&rhgPointerTraceEnabled()&&rhgTakePointerTrace(&rhgTraceMoveEvents)){
        fprintf(stderr,"{\"type\":\"guest-pointer-event\",\"x\":%.9f,\"y\":%.9f,\"dx\":%.9f,\"dy\":%.9f}\n",input.x,input.y,input.deltaX,input.deltaY);
        atomic_store(&rhgTraceGameReads,2);atomic_store(&rhgTraceFrameworkReads,2);
    }
    if(!isfinite(input.x)||!isfinite(input.y)||!isfinite(input.deltaX)||!isfinite(input.deltaY))rhgFail(@"invalid-input-coordinates");
    if(input.type==RHG_KEY_DOWN||input.type==RHG_KEY_UP){if(input.keyCode>255)rhgFail(@"invalid-input-keycode");rhgHeldKeys[input.keyCode]=input;rhgKeyHeld[input.keyCode]=input.type==RHG_KEY_DOWN;}
    if(input.type==RHG_MOUSE_DOWN||input.type==RHG_MOUSE_UP){if(input.button>31)rhgFail(@"unsupported-mouse-button");rhgHeldButtons[input.button]=input;rhgButtonHeld[input.button]=input.type==RHG_MOUSE_DOWN;}
    if(input.type==RHG_FLAGS){rhgHeldModifiers=input.modifiers;if(input.keyCode<256){rhgHeldFlags[input.keyCode]=input;rhgFlagHeld[input.keyCode]=input.modifiers!=0;}if(!input.modifiers)memset(rhgFlagHeld,0,sizeof rhgFlagHeld);}
    if(input.type==RHG_SCROLL){if(!RHGScrollInputValid(&input))rhgFail(@"invalid-scroll-input");rhgLastScroll=input;rhgScrollActive=(input.scrollPhase&(NSEventPhaseBegan|NSEventPhaseChanged|NSEventPhaseMayBegin)) || (input.scrollMomentumPhase&(NSEventPhaseBegan|NSEventPhaseChanged));}
    // The host sends normalized positions. Guest AppKit events use logical
    // content points, independently of host-view size or drawable pixel size.
    NSRect content=cocoa ? cocoa.contentView.bounds : rhgContentRect();input.x*=content.size.width;
    BOOL flipped=[target isKindOfClass:NSView.class]&&[(NSView*)target isFlipped];
    input.y=(flipped?input.y:1-input.y)*content.size.height;
    NSEvent *event=nil;SEL selector=NULL;NSEventModifierFlags flags=(NSEventModifierFlags)input.modifiers;
    if(input.charactersLength>sizeof input.characters)rhgFail(@"invalid-input-text");
    NSString *characters=[[NSString alloc]initWithBytes:input.characters length:input.charactersLength encoding:NSUTF8StringEncoding];
    if(!characters)rhgFail(@"invalid-input-encoding");
    if(input.type==RHG_KEY_DOWN || input.type==RHG_KEY_UP || input.type==RHG_FLAGS) {
        NSEventType type=input.type==RHG_KEY_DOWN?NSEventTypeKeyDown:input.type==RHG_KEY_UP?NSEventTypeKeyUp:NSEventTypeFlagsChanged;
        event=[NSEvent keyEventWithType:type location:NSZeroPoint modifierFlags:flags timestamp:input.timestamp windowNumber:window.windowNumber
            context:nil characters:characters charactersIgnoringModifiers:characters isARepeat:input.repeat!=0 keyCode:(unsigned short)input.keyCode];
        selector=input.type==RHG_KEY_DOWN?@selector(keyDown:):input.type==RHG_KEY_UP?@selector(keyUp:):@selector(flagsChanged:);
    } else if(input.type==RHG_MOUSE_MOVE || input.type==RHG_MOUSE_DOWN || input.type==RHG_MOUSE_UP) {
        if(input.button>31)rhgFail(@"unsupported-mouse-button");
        CGEventType type=input.type==RHG_MOUSE_MOVE?kCGEventMouseMoved:input.type==RHG_MOUSE_DOWN?
            (input.button==0?kCGEventLeftMouseDown:input.button==1?kCGEventRightMouseDown:kCGEventOtherMouseDown):
            (input.button==0?kCGEventLeftMouseUp:input.button==1?kCGEventRightMouseUp:kCGEventOtherMouseUp);
        CGEventRef cg=CGEventCreateMouseEvent(NULL,type,CGPointMake(input.x,input.y),(CGMouseButton)input.button);
        if(!cg)rhgFail(@"mouse-event-unavailable");CGEventSetFlags(cg,(CGEventFlags)flags);
        CGEventSetDoubleValueField(cg,kCGMouseEventDeltaX,input.deltaX);CGEventSetDoubleValueField(cg,kCGMouseEventDeltaY,input.deltaY);
        CGEventSetIntegerValueField(cg,kCGMouseEventClickState,input.clickCount);event=[NSEvent eventWithCGEvent:cg];CFRelease(cg);
        selector=input.type==RHG_MOUSE_MOVE?@selector(mouseMoved:):input.type==RHG_MOUSE_DOWN?
            (input.button==0?@selector(mouseDown:):input.button==1?@selector(rightMouseDown:):@selector(otherMouseDown:)):
            (input.button==0?@selector(mouseUp:):input.button==1?@selector(rightMouseUp:):@selector(otherMouseUp:));
    } else if(input.type==RHG_SCROLL) {
        CGEventRef cg=RHGCreateScrollEvent(&input);
        if(!cg)rhgFail(@"scroll-event-unavailable");CGEventSetFlags(cg,(CGEventFlags)flags);CGEventSetLocation(cg,CGPointMake(input.x,input.y));if(isfinite(input.timestamp)&&input.timestamp>=0&&input.timestamp<1000000000)CGEventSetTimestamp(cg,(CGEventTimestamp)(input.timestamp*1e9));event=[NSEvent eventWithCGEvent:cg];CFRelease(cg);selector=@selector(scrollWheel:);
    } else {rhgFail(@"unknown-input-kind");}
    if(event)objc_setAssociatedObject(event,&rhgInputKey,[NSData dataWithBytes:&input length:sizeof input],OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if(event){Class type=object_getClass(event);rhgHook(type,@selector(deltaX),(IMP)rhgEventDelta);rhgHook(type,@selector(deltaY),(IMP)rhgEventDelta);
        rhgHook(type,@selector(scrollingDeltaX),(IMP)rhgEventDelta);rhgHook(type,@selector(scrollingDeltaY),(IMP)rhgEventDelta);
        rhgHook(type,@selector(hasPreciseScrollingDeltas),(IMP)rhgEventScrollBool);rhgHook(type,@selector(isDirectionInvertedFromDevice),(IMP)rhgEventScrollBool);
        rhgHook(type,@selector(phase),(IMP)rhgEventScrollPhase);rhgHook(type,@selector(momentumPhase),(IMP)rhgEventScrollPhase);
        rhgHook(type,@selector(locationInWindow),(IMP)rhgEventLocation);rhgHook(type,@selector(window),(IMP)rhgEventWindow);
        rhgHook(type,@selector(windowNumber),(IMP)rhgEventWindowNumber);}
    if(event&&cocoa)[cocoa sendEvent:event];
    else if(event&&selector&&[target respondsToSelector:selector])((void(*)(id,SEL,id))[target methodForSelector:selector])(target,selector,event);
    if(input.type==RHG_SCROLL && (input.scrollPhase==NSEventPhaseCancelled || input.scrollMomentumPhase==NSEventPhaseEnded || input.scrollMomentumPhase==NSEventPhaseCancelled))rhgLatchedScrollTarget=nil;
}
static void rhgConnect(void) {
    static dispatch_once_t once;
    dispatch_once(&once,^{
        const char *name=getenv("READY_HOSTED_GAME_SERVICE"),*nonce=getenv("READY_HOSTED_GAME_NONCE");
        if(!name || strncmp(name,RHG_SERVICE_PREFIX,strlen(RHG_SERVICE_PREFIX)) || !nonce || strlen(nonce)!=RHG_NONCE_BYTES*2)rhgFail(@"missing-owned-host-configuration");
        for(unsigned i=0;i<RHG_NONCE_BYTES;i++){int a=rhgHex(nonce[i*2]),b=rhgHex(nonce[i*2+1]);if(a<0||b<0)rhgFail(@"invalid-host-capability");rhgNonce[i]=(uint8_t)((a<<4)|b);}
        if(bootstrap_look_up(bootstrap_port,name,&rhgPeer) || mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&rhgReceive) || (!rhgRemoteLayerMode()&&mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&rhgAcquireReceive)))rhgFail(@"host-lookup-failed");
        const BOOL external=rhgWantsExternalMetal();
        uint32_t wanted=external?RHG_MAX_FRAMES_IN_FLIGHT:2;const char *depth=getenv("READY_HOSTED_FRAMES_IN_FLIGHT");
        if(depth){if(!strcmp(depth,"1"))wanted=1;else if(!strcmp(depth,"2"))wanted=2;else if(!strcmp(depth,"3")&&external)wanted=3;else rhgFail(@"invalid-frame-depth-policy");}
        if(!rhgRemoteLayerMode()){(void)rhgPresentationWorker();rhgRenderLock=[NSLock new];rhgOutstandingFrames=[NSMutableArray new];}
        RHGReply hello=rhgExchange(RHG_HELLO,(RHGRequest){.reserved=rhgRemoteLayerMode()?RHG_TRANSPORT_REMOTE_LAYER:RHG_TRANSPORT_SURFACE,.framesInFlight=rhgRemoteLayerMode()?0:wanted});
        if(!rhgRemoteLayerMode()){
            if(hello.framesInFlight!=wanted)rhgFail(@"frame-depth-not-adopted");
            rhgFrameDepth=hello.framesInFlight;rhgConfigurationGeneration=hello.configurationGeneration;
            rhgFrameAvailable=dispatch_semaphore_create(rhgFrameDepth);
        }
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE,0),^{
            for(;;){@autoreleasepool{
                RHGReply reply={0};if(!rhgTryPoll(&reply)){usleep(8000);continue;}
                // Apply the activity lease before dispatching input to Main:
                // loading may block Main and the logical window may not exist.
                for(unsigned i=0;i<reply.eventCount;i++){
                    if(reply.events[i].type==RHG_OVERLAY_ANIMATE){rhgReceiveOverlayAnimation(reply.events[i]);reply.events[i].type=0;}
                    else if(reply.events[i].type==RHG_OVERLAY_STATE){
                        rhgReceiveOverlayState(reply.events[i]);
                        // This control event is consumed here; it is never
                        // synthesized as guest keyboard or Cocoa input.
                        reply.events[i].type=0;
                    }else rhgActivityForTrustedFocus(reply.events[i]);
                }
                if(reply.eventCount)dispatch_async(dispatch_get_main_queue(),^{
                    for(unsigned i=0;i<reply.eventCount;i++)if(reply.events[i].type)rhgDeliverInput(reply.events[i]);
                });
                // Bound idle polling; full batches drain promptly while yielding
                // between RPCs so rendering can acquire the shared transaction lock.
                usleep(reply.eventCount==RHG_MAX_EVENTS?1000:8000);
            }}
        });
    });
}

// Hook only queues/buffers created by the unchanged guest. No probe queue or
// command buffer is created by this shim; encoder work remains the guest's.
static IMP rhgOriginal(id object,SEL selector) {
    [rhgHookLock lock];IMP result=NULL;
    for(Class type=object_getClass(object);type&&!result;type=class_getSuperclass(type)) {
        result=[rhgOriginals[[NSString stringWithFormat:@"%p:%s",type,sel_getName(selector)]] pointerValue];
    }
    [rhgHookLock unlock];if(!result)rhgFail(@"missing-original-metal-method");return result;
}
static char rhgGestureListKey,rhgGestureViewKey;
static BOOL rhgHostedView(NSView *view){return rhgWindow && view.window==(id)rhgWindow;}
static NSMutableArray *rhgGestureList(NSView *view,BOOL create) {
    NSMutableArray *list=objc_getAssociatedObject(view,&rhgGestureListKey);
    if(!list&&create){list=[NSMutableArray new];objc_setAssociatedObject(view,&rhgGestureListKey,list,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
    return list;
}
static id rhgGestureView(NSGestureRecognizer *recognizer,SEL selector) {
    RHGWeakWindow *link=objc_getAssociatedObject(recognizer,&rhgGestureViewKey);
    if(link)return link.window;
    return ((id(*)(id,SEL))rhgOriginal(recognizer,selector))(recognizer,selector);
}
static id rhgGetGestures(NSView *view,SEL selector) {
    if(!rhgHostedView(view))return ((id(*)(id,SEL))rhgOriginal(view,selector))(view,selector);
    return [rhgGestureList(view,NO) copy]?:@[];
}
static void rhgAddGesture(NSView *view,SEL selector,NSGestureRecognizer *recognizer) {
    if(!rhgHostedView(view)){((void(*)(id,SEL,id))rhgOriginal(view,selector))(view,selector,recognizer);return;}
    if(![recognizer isKindOfClass:NSGestureRecognizer.class])rhgFail(@"invalid-logical-gesture-recognizer");
    rhgNoGestureProvider();
    RHGWeakWindow *previous=objc_getAssociatedObject(recognizer,&rhgGestureViewKey);
    NSView *old=previous.window;
    if(old&&old!=view)[rhgGestureList(old,NO)removeObjectIdenticalTo:recognizer];
    NSMutableArray *list=rhgGestureList(view,YES);if(![list containsObject:recognizer])[list addObject:recognizer];
    RHGWeakWindow *link=[RHGWeakWindow new];link.window=view;
    objc_setAssociatedObject(recognizer,&rhgGestureViewKey,link,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    rhgHook(object_getClass(recognizer),@selector(view),(IMP)rhgGestureView);
}
static void rhgRemoveGesture(NSView *view,SEL selector,NSGestureRecognizer *recognizer) {
    if(!rhgHostedView(view)){((void(*)(id,SEL,id))rhgOriginal(view,selector))(view,selector,recognizer);return;}
    [rhgGestureList(view,NO)removeObjectIdenticalTo:recognizer];
    RHGWeakWindow *link=objc_getAssociatedObject(recognizer,&rhgGestureViewKey);if(link.window==view)link.window=nil;
}
static void rhgSetGestures(NSView *view,SEL selector,NSArray *recognizers) {
    if(!rhgHostedView(view)){((void(*)(id,SEL,id))rhgOriginal(view,selector))(view,selector,recognizers);return;}
    if(recognizers && (![recognizers isKindOfClass:NSArray.class]||recognizers.count>1024))rhgFail(@"invalid-logical-gesture-list");
    for(NSGestureRecognizer *recognizer in [rhgGestureList(view,NO)copy])rhgRemoveGesture(view,@selector(removeGestureRecognizer:),recognizer);
    for(NSGestureRecognizer *recognizer in recognizers)rhgAddGesture(view,@selector(addGestureRecognizer:),recognizer);
}
static char rhgCursorRectsKey;
static void rhgLogicalCursorNotice(void){static dispatch_once_t once;dispatch_once(&once,^{
    const char text[]="{\"type\":\"hosted-shim-limitation\",\"reason\":\"hosted-cursor-rects-logical-only\",\"nativeCursorRegistration\":false}\n";
    (void)write(STDERR_FILENO,text,sizeof text-1);
});}
static uintptr_t rhgOpaqueCursor(__unsafe_unretained NSCursor *cursor) {
    uintptr_t pointer=(uintptr_t)(__bridge const void*)cursor;
    // Do not send a class-check message or retain an untrusted receiver. In
    // particular the observed CGFLOAT_MAX bit pattern is never an object.
    if(pointer<4096 || pointer==UINT64_C(0x7fefffffffffffff) || pointer%sizeof(void*)!=0)rhgFail(@"invalid-logical-cursor-argument");
    return pointer;
}
static NSMutableArray *rhgCursorRects(NSView *view,BOOL create){
    NSMutableArray *list=objc_getAssociatedObject(view,&rhgCursorRectsKey);
    if(!list&&create){list=[NSMutableArray new];objc_setAssociatedObject(view,&rhgCursorRectsKey,list,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
    return list;
}
static void rhgAddCursorRect(NSView *view,SEL selector,NSRect rect,__unsafe_unretained NSCursor *cursor) {
    if(!rhgHostedView(view)){((void(*)(id,SEL,NSRect,NSCursor*))rhgOriginal(view,selector))(view,selector,rect,cursor);return;}
    uintptr_t pointer=rhgOpaqueCursor(cursor);
    if(!isfinite(rect.origin.x)||!isfinite(rect.origin.y)||!isfinite(rect.size.width)||!isfinite(rect.size.height)||rect.size.width<0||rect.size.height<0)rhgFail(@"invalid-logical-cursor-rect");
    rhgLogicalCursorNotice();NSMutableArray *list=rhgCursorRects(view,YES);
    for(NSDictionary *entry in list)if(NSEqualRects([entry[@"rect"]rectValue],rect)&&[entry[@"cursor"]pointerValue]==(const void*)pointer)return;
    if(list.count>=256)rhgFail(@"logical-cursor-rect-limit");
    [list addObject:@{@"rect":[NSValue valueWithRect:rect],@"cursor":[NSValue valueWithPointer:(const void*)pointer]}];
}
static void rhgRemoveCursorRect(NSView *view,SEL selector,NSRect rect,__unsafe_unretained NSCursor *cursor) {
    if(!rhgHostedView(view)){((void(*)(id,SEL,NSRect,NSCursor*))rhgOriginal(view,selector))(view,selector,rect,cursor);return;}
    uintptr_t pointer=rhgOpaqueCursor(cursor);NSMutableArray *list=rhgCursorRects(view,NO);
    for(NSDictionary *entry in [list copy])if(NSEqualRects([entry[@"rect"]rectValue],rect)&&[entry[@"cursor"]pointerValue]==(const void*)pointer)[list removeObjectIdenticalTo:entry];
}
static void rhgDiscardCursorRects(NSView *view,SEL selector) {
    if(!rhgHostedView(view)){((void(*)(id,SEL))rhgOriginal(view,selector))(view,selector);return;}
    [rhgCursorRects(view,NO)removeAllObjects];
}
static void rhgPrepareHookStorage(void){static dispatch_once_t once;dispatch_once(&once,^{rhgHookLock=[NSRecursiveLock new];rhgOriginals=[NSMutableDictionary new];});}
static void rhgHook(Class type,SEL selector,IMP hook) {
    rhgPrepareHookStorage();
    [rhgHookLock lock];Method method=class_getInstanceMethod(type,selector);
    if(method && method_getImplementation(method)!=hook) {
        NSString *key=[NSString stringWithFormat:@"%p:%s",type,sel_getName(selector)];
        IMP current=method_getImplementation(method);
        IMP original=[rhgOriginals[key] pointerValue];
        if(!original){
            original=current;rhgOriginals[key]=[NSValue valueWithPointer:original];
        }
        // A previous overlay may have restored this method. Reinstall our
        // wrapper without replacing the saved original or another interceptor.
        if(current==original){
            if(!class_addMethod(type,selector,hook,method_getTypeEncoding(method)))method_setImplementation(class_getInstanceMethod(type,selector),hook);
        }
    }
    [rhgHookLock unlock];
}
#if defined(__arm64__)
@interface RHGDrawable:NSObject<RNMHostedDrawable>
@property(strong)dispatch_semaphore_t displayCredit;
#else
@interface RHGDrawable:NSObject<CAMetalDrawable>
#endif
@property(strong)id<MTLTexture>texture;
@property(strong)CAMetalLayer *layer;
@property IOSurfaceRef importedSurface;
@property uint64_t frameID,generation;
@property uint32_t surfaceID,presentMode;
@property double presentTime,gpuSeconds;
@property BOOL fenceRegistered,gpuComplete,presentRequested,presentSent;
@property(nonatomic,strong)id<MTLResidencySet> importedResidency API_AVAILABLE(macos(15.0));
@property BOOL residencyEnded;
-(void)endImportedResidency;
@end
static void rhgRegisterDrawable(RHGDrawable *drawable){
    [rhgRenderLock lock];
    if(rhgOutstandingFrames.count>=rhgFrameDepth||drawable.frameID!=rhgNextExpectedFrameID||drawable.generation!=rhgConfigurationGeneration||rhgNextExpectedFrameID==UINT64_MAX)rhgFail(@"invalid-acquire-frame-identity");
    rhgNextExpectedFrameID++;[rhgOutstandingFrames addObject:drawable];[rhgRenderLock unlock];
}
static BOOL rhgReadyForPresent(RHGDrawable*drawable){@synchronized(drawable){return drawable.gpuComplete&&drawable.presentRequested&&!drawable.presentSent;}}
static void rhgTryPresent(RHGDrawable *drawable) {
    if(!rhgReadyForPresent(drawable))return;
    [rhgRenderLock lock];
    if(![rhgOutstandingFrames containsObject:drawable])rhgFail(@"unregistered-present-frame");
    if(rhgPresentWorkerScheduled||!rhgReadyForPresent(rhgOutstandingFrames.firstObject)){[rhgRenderLock unlock];return;}
    rhgPresentWorkerScheduled=YES;[rhgRenderLock unlock];
    // Never wait for an earlier fence on this worker. An incomplete head leaves
    // the pump idle; its own later callback will restart it without a lost wakeup.
    dispatch_async(rhgPresentationWorker(),^{@autoreleasepool{
        for(;;){
            [rhgRenderLock lock];RHGDrawable*frame=rhgOutstandingFrames.firstObject;
            if(!frame||!rhgReadyForPresent(frame)){rhgPresentWorkerScheduled=NO;[rhgRenderLock unlock];return;}
            RHGRequest request={0};
            @synchronized(frame){frame.presentSent=YES;request.frameID=frame.frameID;request.surfaceID=frame.surfaceID;request.configurationGeneration=frame.generation;request.presentMode=frame.presentMode;request.presentTime=frame.presentTime;request.gpuSeconds=frame.gpuSeconds;}
            [rhgRenderLock unlock];
            [frame endImportedResidency]; // Only after this frame's genuine GPU fence.
            RHGReply reply=rhgExchange(RHG_PRESENT,request);
            if(reply.frameID!=frame.frameID||reply.surfaceID!=frame.surfaceID||reply.configurationGeneration!=frame.generation)rhgFail(@"present-surface-identity-changed");
            [rhgRenderLock lock];if(rhgOutstandingFrames.firstObject!=frame)rhgFail(@"present-order-changed");[rhgOutstandingFrames removeObjectAtIndex:0];[rhgRenderLock unlock];
            dispatch_semaphore_signal(rhgFrameAvailable); // This exact accepted frame, never an early fence-only credit.
        }
    }});
}
static void rhgRequestPresent(RHGDrawable *drawable,uint32_t mode,double time) {
    if(!isfinite(time)||time<0)rhgFail(@"invalid-presentation-time");
    @synchronized(drawable){if(!drawable.fenceRegistered||drawable.presentRequested)rhgFail(@"unfenced-or-duplicate-present");
        drawable.presentRequested=YES;drawable.presentMode=mode;drawable.presentTime=time;}
    rhgTryPresent(drawable);
}
#if defined(__arm64__)
// The verified Ready host owns the decoder and the destination drawable.
// This guest transfers a bounded compressed packet, never the framebuffer.
#define RNP_COMPONENT "drawable"
#import "ReadyNativeProfile.h"
// Profile only. Identify the encoded picture, not the packet: every block
// header carries a frame counter (bits 28...30 of its first word).
static uint64_t rhgPictureHash(const void *packet,size_t length){
    const uint8_t *bytes=packet;
    uint64_t hash=0xcbf29ce484222325ull;
    for(size_t at=0;at+8<=length;){
        uint32_t head[2];
        memcpy(head,bytes+at,sizeof head);
        const bool sequence=head[0]>>31;
        size_t words=sequence?2:(head[0]>>16)&0xfff;
        if(words<2 || words>(length-at)/4)return 0;
        head[0]&=~0x70000000u;
        hash=(hash^(head[0]|(uint64_t)head[1]<<32))*0x9e3779b97f4a7c15ull;
        for(size_t i=2;i<words;i+=2){
            uint64_t value=0;
            memcpy(&value,bytes+at+4*i,words-i>1?8:4);
            hash=(hash^value)*0x9e3779b97f4a7c15ull;
            hash^=hash>>29;
        }
        at+=4*words;
    }
    return hash?:1;
}
static void rhgSendPacket(RHGDrawable *frame,const void *packet,size_t length,uint64_t startNS,uint64_t packetNS){
    id<MTLTexture> texture=frame.texture;
    if(!packet || length<8 || length>RHG_NATIVE_PYROWAVE_MAX_BYTES || length%4)
        rhgFail(@"pyrowave-invalid-packet");
    RHGNativePyrowaveRequest request={0};
    request.h=(mach_msg_header_t){
        .msgh_bits=MACH_MSGH_BITS_COMPLEX|MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_size=sizeof request,.msgh_remote_port=rhgPeer,.msgh_local_port=rhgReceive};
    request.body.msgh_descriptor_count=1;
    request.packet=(mach_msg_ool_descriptor_t){.address=(void *)packet,.size=(mach_msg_size_t)length,
        .deallocate=FALSE,.copy=MACH_MSG_VIRTUAL_COPY,.type=MACH_MSG_OOL_DESCRIPTOR};
    request.magic=RHG_MAGIC;
    request.version=RHG_VERSION;
    request.op=RHG_NATIVE_PYROWAVE_FRAME;
    memcpy(request.nonce,rhgNonce,sizeof rhgNonce);
    request.frameID=frame.frameID;
    request.surfaceID=frame.surfaceID;
    request.configurationGeneration=frame.generation;
    request.width=(uint32_t)texture.width;
    request.height=(uint32_t)texture.height;
    request.pixelFormat=(uint32_t)texture.pixelFormat;
    pthread_mutex_lock(&rhgRPCLock);
    request.requestID=rhgNextRequestID();
    const uint64_t begun=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    rhgCheckHost(RHGSendRequest(&request.h,rhgPeer,begun,RHG_REPLY_TOTAL_MS),@"pyrowave-send-failed");
    RHGReply ack=rhgReceiveLocked(request.op,request.requestID,begun,&rhgRPCLock,rhgReceive);
    if(ack.frameID!=frame.frameID || ack.surfaceID!=frame.surfaceID || ack.configurationGeneration!=frame.generation)
        rhgFail(@"pyrowave-drawable-ticket-mismatch");
    if(startNS){
        const uint64_t endNS=RNPNow();
        RNPRecord(5,startNS,endNS,frame.frameID,length,packetNS,rhgPictureHash(packet,length));
    }
}
static void rhgSendPyrowave(RHGDrawable *frame){
    const uint64_t startNS=RNPNow();
    const void *packet=NULL;
    size_t length=0;
    if(!RNMEncodeDrawable(frame.texture,&packet,&length))rhgFail(@"pyrowave-encode-failed");
    rhgSendPacket(frame,packet,length,startNS,RNPNow());
}
#endif
@implementation RHGDrawable
#if defined(__arm64__)
// An acquired ticket can only retire after the host accepts its exact frame.
// A terminal submission failure before present must end this session: a local
// credit or a fabricated PRESENT would put the two drawable pools out of sync.
-(void)rnmPresentationFailed {
    @synchronized(self){
        if(self.fenceRegistered||self.presentRequested||self.presentSent)return;
        self.fenceRegistered=YES;
    }
    rhgFail(@"native-command-buffer-failed");
}
-(NSString *)rnmPresentMode:(uint32_t)mode time:(CFTimeInterval)time gpuSeconds:(double)duration {
    if(self.displayCredit){
        // No Mac drawable is acquired in this mode. This counter advances
        // only on the serial submission queue after the owner accepts a frame.
        static uint64_t accepted;
        if(!rhgExternalMetal || !RNMExternalDisplay() || !isfinite(duration) || duration<0 || duration>600 ||
           !isfinite(time) || time<0 || mode>RHG_PRESENT_MIN_DURATION || accepted==UINT64_MAX)
            rhgFail(@"invalid-native-display-request");
        @synchronized(self){
            if(self.fenceRegistered)return @"Duplicate external display presentation";
            self.fenceRegistered=YES;
        }
        if(!RNMDisplayDrawable(self.texture))rhgFail(@"native-display-present-failed");
        RHGRequest request={.frameID=++accepted,.width=(uint32_t)self.texture.width,
            .height=(uint32_t)self.texture.height,.pixelFormat=(uint32_t)self.texture.pixelFormat,
            .deviceRegistryID=self.texture.device.registryID,.gpuSeconds=duration};
        RHGReply reply=rhgExchange(RHG_NATIVE_DISPLAY_PRESENT,request);
        if(reply.frameID!=request.frameID)rhgFail(@"native-display-frame-ack-mismatch");
        dispatch_semaphore_signal(self.displayCredit);
        self.displayCredit=nil;
        return nil;
    }
    IOSurfaceRef surface=[self rnmClaimSurfaceForMode:mode time:time gpuSeconds:duration];
    if(!surface)return @"Duplicate Ready Metal presentation";
    if(RNMPyrowave()){
        rhgSendPyrowave(self);
    } else {
        size_t pitch=IOSurfaceGetBytesPerRow(surface);
        if(IOSurfaceLock(surface,0,NULL)!=kIOReturnSuccess)rhgFail(@"native-present-lock-failed");
        // Transfer directly into the destination rows. The transport handles
        // alignment gaps without touching or sending any IOSurface padding.
        BOOL ok=RNMReadDrawable(self.texture,IOSurfaceGetBaseAddress(surface),pitch);
        if(IOSurfaceUnlock(surface,0,NULL)!=kIOReturnSuccess)rhgFail(@"native-present-unlock-failed");
        if(!ok)rhgFail(@"native-present-readback-failed");
    }
    @synchronized(self){self.gpuComplete=YES;self.gpuSeconds=duration;}
    rhgRequestPresent(self,mode,time);
    return nil;
}
// This is the same acquired surface and ticket the host will present.
// The guest never creates an Apple command queue for this path. NULL: claimed already.
-(IOSurfaceRef)rnmClaimSurfaceForMode:(uint32_t)mode time:(CFTimeInterval)time gpuSeconds:(double)duration {
    IOSurfaceRef surface=self.importedSurface;
    if(!rhgExternalMetal || !surface || !isfinite(duration) || duration<0 || duration>600 ||
       IOSurfaceGetID(surface)!=self.surfaceID || !isfinite(time) || time<0 || mode>RHG_PRESENT_MIN_DURATION)
        rhgFail(@"invalid-native-present-ticket");
    if(IOSurfaceGetPlaneCount(surface)!=0 || IOSurfaceGetBytesPerElement(surface)!=4 ||
       IOSurfaceGetPixelFormat(surface)!=(OSType)'BGRA')
        rhgFail(@"native-present-needs-linear-bgra8");
    size_t width=IOSurfaceGetWidth(surface), height=IOSurfaceGetHeight(surface), pitch=IOSurfaceGetBytesPerRow(surface);
    if(!width || !height || width!=self.texture.width || height!=self.texture.height ||
       pitch<width*4 || height>IOSurfaceGetAllocSize(surface)/pitch)
        rhgFail(@"invalid-native-present-extent");
    @synchronized(self){
        if(self.fenceRegistered||self.presentRequested)return NULL;
        self.fenceRegistered=YES;
    }
    return surface;
}
// Asynchronous session: the encode is posted by the caller and its packet
// arrives later. The duration comes with it.
-(NSString *)rnmPreparePacketPresentMode:(uint32_t)mode time:(CFTimeInterval)time {
    return [self rnmClaimSurfaceForMode:mode time:time gpuSeconds:0]?nil:@"Duplicate Ready Metal presentation";
}
-(void)rnmPresentPacket:(const void *)bytes length:(size_t)length mode:(uint32_t)mode time:(CFTimeInterval)time
             gpuSeconds:(double)duration posted:(uint64_t)postedNS arrived:(uint64_t)arrivedNS {
    if(!isfinite(duration) || duration<0 || duration>600)rhgFail(@"invalid-native-present-ticket");
    rhgSendPacket(self,bytes,length,postedNS,arrivedNS);
    @synchronized(self){self.gpuComplete=YES;self.gpuSeconds=duration;}
    rhgRequestPresent(self,mode,time);
}
-(void)rnmPacketFailed:(NSString *)reason {
    rhgFail(reason);
}
#endif
-(void)endImportedResidency {
    if(@available(macOS 15.0,*)) {
        id<MTLResidencySet> owned=nil;
        @synchronized(self){if(_residencyEnded)return;_residencyEnded=YES;owned=_importedResidency;_importedResidency=nil;}
        [owned endResidency];
    }
}
-(void)dealloc{
#if defined(__arm64__)
    if(_displayCredit)dispatch_semaphore_signal(_displayCredit);
#endif
    [self endImportedResidency];if(_importedSurface)CFRelease(_importedSurface);
}
-(NSUInteger)drawableID{return (NSUInteger)self.frameID;}
-(CFTimeInterval)presentedTime{return 0;} // Host ACK is present CALL, not on-glass.
-(void)present{rhgRequestPresent(self,RHG_PRESENT_NORMAL,0);}
-(void)presentAtTime:(CFTimeInterval)value{rhgRequestPresent(self,RHG_PRESENT_AT_TIME,value);}
-(void)presentAfterMinimumDuration:(CFTimeInterval)value{rhgRequestPresent(self,RHG_PRESENT_MIN_DURATION,value);}
-(void)addPresentedHandler:(MTLDrawablePresentedHandler)handler{(void)handler;rhgFail(@"on-glass-presented-callback-unsupported");}
-(void)doesNotRecognizeSelector:(SEL)selector{rhgFailSelector(@"unsupported-drawable-selector",self.class,selector);}
@end
static RHGDrawable *rhgProxy(id value) {if(![value isKindOfClass:RHGDrawable.class])rhgFail(@"non-hosted-drawable");return value;}
static char rhgBufferDrawablesKey;

static void rhgRecordBufferDrawable(id buffer, id drawable) {
    if(!buffer || !drawable) return;
    NSMutableArray *drawables = objc_getAssociatedObject(buffer, &rhgBufferDrawablesKey);
    if(!drawables) {
        drawables = [NSMutableArray array];
        objc_setAssociatedObject(buffer, &rhgBufferDrawablesKey, drawables, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    [drawables addObject:drawable];
}

static void rhgBufferCommit(id buffer, SEL selector) {
    NSArray *drawables = objc_getAssociatedObject(buffer, &rhgBufferDrawablesKey);
    objc_setAssociatedObject(buffer, &rhgBufferDrawablesKey, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if(ReadyMetricsGetMode() == READY_METRICS_MODE_HUD && drawables.count > 0) {
        for(id drawable in drawables) {
            if([drawable conformsToProtocol:@protocol(CAMetalDrawable)]) {
                id<CAMetalDrawable> d = (id<CAMetalDrawable>)drawable;
                if(d.texture) {
                    rmSetupHudMetal([buffer device]);
                    rmEncodeHudOnTarget(buffer, d.texture);
                }
            }
        }
    }
    if(ReadyMetricsGetMode() != READY_METRICS_MODE_DISABLED) {
        [buffer addCompletedHandler:^(id<MTLCommandBuffer> done){
            if(done.status == MTLCommandBufferStatusCompleted) {
                CFTimeInterval gStart = done.GPUStartTime;
                CFTimeInterval gEnd = done.GPUEndTime;
                if(gStart > 0 && gEnd > gStart && isfinite(gStart) && isfinite(gEnd)) {
                    ReadyMetricsRecordGpuWork(gStart, gEnd, YES);
                }
            }
        }];
    }
    IMP original = rhgOriginal(buffer, selector);
    if(original) ((void(*)(id, SEL))original)(buffer, selector);
}

static void rhgBufferPresent(id<MTLCommandBuffer>buffer,id value,uint32_t mode,double time) {
    uint64_t beginNs = rmNowNs();
    RHGDrawable *drawable=rhgProxy(value);
    if(ReadyMetricsGetMode() == READY_METRICS_MODE_HUD && drawable.texture) {
        rmSetupHudMetal([buffer device]);
        rmEncodeHudOnTarget(buffer, drawable.texture);
    }
    @synchronized(drawable){if(drawable.fenceRegistered)rhgFail(@"drawable-already-fenced");drawable.fenceRegistered=YES;}
    [buffer addCompletedHandler:^(id<MTLCommandBuffer>completed){
        if(completed.status!=MTLCommandBufferStatusCompleted)rhgFail(@"guest-metal-command-failed");
        @synchronized(drawable){drawable.gpuSeconds=MAX(0,completed.GPUEndTime-completed.GPUStartTime);drawable.gpuComplete=YES;}
        rhgTryPresent(drawable);
        if(ReadyMetricsGetMode() != READY_METRICS_MODE_DISABLED){
            CFTimeInterval gStart = completed.GPUStartTime;
            CFTimeInterval gEnd = completed.GPUEndTime;
            if(gStart > 0 && gEnd > gStart && isfinite(gStart) && isfinite(gEnd)){
                ReadyMetricsRecordGpuWork(gStart, gEnd, YES);
            }
        }
    }];
    rhgRequestPresent(drawable,mode,time);
    if(ReadyMetricsGetMode() != READY_METRICS_MODE_DISABLED){
        uint64_t cpuNs = rmNowNs() - beginNs;
        ReadyMetricsRecordPresentCall(cpuNs);
    }
}
static void rhgPresent0(id buffer,SEL selector,id drawable){
    if(rhgRemoteLayerMode()){
        uint64_t before=ReadyMetricsGetMode()!=READY_METRICS_MODE_DISABLED ? rmNowNs() : 0;
        rhgRecordBufferDrawable(buffer, drawable);
        IMP original = rhgOriginal(buffer, selector);
        if(original) ((void(*)(id, SEL, id))original)(buffer, selector, drawable);
        if(before)ReadyMetricsRecordPresentCall(rmNowNs()-before);
    } else {
        (void)selector;rhgBufferPresent(buffer,drawable,RHG_PRESENT_NORMAL,0);
    }
}
static void rhgPresentTime(id buffer,SEL selector,id drawable,double time){
    if(rhgRemoteLayerMode()){
        uint64_t before=ReadyMetricsGetMode()!=READY_METRICS_MODE_DISABLED ? rmNowNs() : 0;
        rhgRecordBufferDrawable(buffer, drawable);
        IMP original = rhgOriginal(buffer, selector);
        if(original) ((void(*)(id, SEL, id, double))original)(buffer, selector, drawable, time);
        if(before)ReadyMetricsRecordPresentCall(rmNowNs()-before);
    } else {
        (void)selector;rhgBufferPresent(buffer,drawable,RHG_PRESENT_AT_TIME,time);
    }
}
static void rhgPresentDuration(id buffer,SEL selector,id drawable,double time){
    if(rhgRemoteLayerMode()){
        uint64_t before=ReadyMetricsGetMode()!=READY_METRICS_MODE_DISABLED ? rmNowNs() : 0;
        rhgRecordBufferDrawable(buffer, drawable);
        IMP original = rhgOriginal(buffer, selector);
        if(original) ((void(*)(id, SEL, id, double))original)(buffer, selector, drawable, time);
        if(before)ReadyMetricsRecordPresentCall(rmNowNs()-before);
    } else {
        (void)selector;rhgBufferPresent(buffer,drawable,RHG_PRESENT_MIN_DURATION,time);
    }
}
static void rhgInstallBuffer(id buffer) {
    if(!buffer)rhgFail(@"missing-guest-command-buffer");Class type=object_getClass(buffer);
    rhgHook(type,@selector(presentDrawable:),(IMP)rhgPresent0);
    rhgHook(type,@selector(presentDrawable:atTime:),(IMP)rhgPresentTime);
    rhgHook(type,@selector(presentDrawable:afterMinimumDuration:),(IMP)rhgPresentDuration);
    rhgHook(type,@selector(commit),(IMP)rhgBufferCommit);
}
static id rhgCommandBuffer0(id queue,SEL selector){id buffer=((id(*)(id,SEL))rhgOriginal(queue,selector))(queue,selector);rhgInstallBuffer(buffer);return buffer;}
static id rhgCommandBuffer1(id queue,SEL selector,id descriptor){id buffer=((id(*)(id,SEL,id))rhgOriginal(queue,selector))(queue,selector,descriptor);rhgInstallBuffer(buffer);return buffer;}
static void rhgWaitDrawable(id<MTL4CommandQueue>queue,SEL selector,id value) API_AVAILABLE(macos(26.0));
static void rhgWaitDrawable(id<MTL4CommandQueue>queue,SEL selector,id value) {
    (void)selector;RHGDrawable *drawable=rhgProxy(value);
    if(queue.device.registryID!=drawable.texture.device.registryID || drawable.presentSent)rhgFail(@"invalid-metal4-drawable-wait");
    // Host nextDrawable has already waited for the actual display allocation.
}
// One context per actual guest queue. No host queue/command buffer is created.
// At most two pending notifications per queue; overall credits remain negotiated.
@interface RHGMetal4FenceState:NSObject
@property(nonatomic,strong)id<MTLSharedEvent> event;
@property(nonatomic,strong)MTLSharedEventListener *listener;
@property uint64_t deviceID,nextValue;
@property(nonatomic,strong)NSMutableSet<NSNumber*> *pendingValues;
@end
@implementation RHGMetal4FenceState @end
static char rhgMetal4FenceStateKey;
static RHGMetal4FenceState *rhgMetal4FenceState(id<MTL4CommandQueue>queue) API_AVAILABLE(macos(26.0));
static RHGMetal4FenceState *rhgMetal4FenceState(id<MTL4CommandQueue>queue) {
    @synchronized(queue){
        RHGMetal4FenceState *state=objc_getAssociatedObject(queue,&rhgMetal4FenceStateKey);
        if(!state){
            state=[RHGMetal4FenceState new];state.deviceID=queue.device.registryID;state.pendingValues=[NSMutableSet new];
            state.event=[queue.device newSharedEvent];if(!state.event)rhgFail(@"metal4-shared-event-unavailable");
            state.listener=[[MTLSharedEventListener alloc]initWithDispatchQueue:rhgGPUCompletionWorker()];
            if(!state.listener)rhgFail(@"metal4-event-listener-unavailable");
            objc_setAssociatedObject(queue,&rhgMetal4FenceStateKey,state,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        if(state.deviceID!=queue.device.registryID)rhgFail(@"metal4-fence-device-changed");
        return state;
    }
}
static void rhgSignalDrawable(id<MTL4CommandQueue>queue,SEL selector,id value) API_AVAILABLE(macos(26.0));
static void rhgSignalDrawable(id<MTL4CommandQueue>queue,SEL selector,id value) {
    (void)selector;RHGDrawable *drawable=rhgProxy(value);
    if(queue.device.registryID!=drawable.texture.device.registryID)rhgFail(@"metal4-device-mismatch");
    @synchronized(drawable){if(drawable.fenceRegistered)rhgFail(@"duplicate-metal4-drawable-signal");drawable.fenceRegistered=YES;}
    RHGMetal4FenceState *state=rhgMetal4FenceState(queue);uint64_t expected;
    @synchronized(state){
        if(state.pendingValues.count>=RHG_MAX_FRAMES_IN_FLIGHT)rhgFail(@"metal4-fence-overlap");
        if(state.nextValue==UINT64_MAX)rhgFail(@"metal4-fence-sequence-exhausted");
        expected=++state.nextValue;[state.pendingValues addObject:@(expected)];
    // Serialize registration plus actual signal submission, not just counter
    // allocation: concurrent producers must never signal value N+1 before N.
    [state.event notifyListener:state.listener atValue:expected block:^(id<MTLSharedEvent>completed,uint64_t signaled){
        // The block retains this context/drawable until the genuine fence fires,
        // including queue-owner teardown. Metal notifications are one-shot.
        @synchronized(state){
            if(completed!=state.event||signaled<expected||![state.pendingValues containsObject:@(expected)])rhgFail(@"metal4-fence-identity-changed");
            [state.pendingValues removeObject:@(expected)];
        }
        @synchronized(drawable){drawable.gpuComplete=YES;}rhgTryPresent(drawable);
    }];
    [queue signalEvent:state.event value:expected]; // Same guest GPU fence; no additional work or pixel copy.
    }
}
static void rhgMTL4CommitOptions(id queue, SEL selector, const id *buffers, NSUInteger count, id options) API_AVAILABLE(macos(26.0)) {
    if(options && ReadyMetricsGetMode() != READY_METRICS_MODE_DISABLED) {
        static char rhgM4OptionsMarker;
        if(!objc_getAssociatedObject(options, &rhgM4OptionsMarker)) {
            objc_setAssociatedObject(options, &rhgM4OptionsMarker, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            if([options respondsToSelector:@selector(addFeedbackHandler:)]) {
                [(MTL4CommitOptions *)options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
                    if(feedback) {
                        CFTimeInterval gStart = feedback.GPUStartTime;
                        CFTimeInterval gEnd = feedback.GPUEndTime;
                        if(gStart > 0 && gEnd > gStart && isfinite(gStart) && isfinite(gEnd)) {
                            ReadyMetricsRecordGpuWork(gStart, gEnd, NO);
                        }
                    }
                }];
            }
        }
    }
    IMP original = rhgOriginal(queue, selector);
    if(original) ((void(*)(id, SEL, const id*, NSUInteger, id))original)(queue, selector, buffers, count, options);
}
static void rhgInstallQueue(id queue,BOOL metal4) {
    if(!queue)rhgFail(@"missing-guest-command-queue");Class type=object_getClass(queue);
    if(metal4) {
        if(@available(macOS 26.0,*)){
            rhgHook(type,@selector(waitForDrawable:),(IMP)rhgWaitDrawable);
            rhgHook(type,@selector(signalDrawable:),(IMP)rhgSignalDrawable);
            rhgHook(type,@selector(commit:count:options:),(IMP)rhgMTL4CommitOptions);
        }
        else rhgFail(@"metal4-unavailable");
    } else {
        rhgHook(type,@selector(commandBuffer),(IMP)rhgCommandBuffer0);
        rhgHook(type,@selector(commandBufferWithUnretainedReferences),(IMP)rhgCommandBuffer0);
        rhgHook(type,@selector(commandBufferWithDescriptor:),(IMP)rhgCommandBuffer1);
    }
}
typedef id (*RHGNew0)(id,SEL) __attribute__((ns_returns_retained));
typedef id (*RHGNew1)(id,SEL,id) __attribute__((ns_returns_retained));
typedef id (*RHGNewCount)(id,SEL,NSUInteger) __attribute__((ns_returns_retained));
typedef id (*RHGNew2)(id,SEL,id,NSError *__autoreleasing *) __attribute__((ns_returns_retained));
static id rhgNewQueue0(id self,SEL selector) __attribute__((ns_returns_retained));
static id rhgNewQueue0(id self,SEL selector){id queue=((RHGNew0)rhgOriginal(self,selector))(self,selector);rhgInstallQueue(queue,selector==@selector(newMTL4CommandQueue));return queue;}
static id rhgNewQueue1(id self,SEL selector,id descriptor) __attribute__((ns_returns_retained));
static id rhgNewQueue1(id self,SEL selector,id descriptor){id queue=((RHGNew1)rhgOriginal(self,selector))(self,selector,descriptor);rhgInstallQueue(queue,NO);return queue;}
static id rhgNewQueueCount(id self,SEL selector,NSUInteger count) __attribute__((ns_returns_retained));
static id rhgNewQueueCount(id self,SEL selector,NSUInteger count){id queue=((RHGNewCount)rhgOriginal(self,selector))(self,selector,count);rhgInstallQueue(queue,NO);return queue;}
static id rhgNewQueue2(id self,SEL selector,id descriptor,NSError *__autoreleasing *error) __attribute__((ns_returns_retained));
static id rhgNewQueue2(id self,SEL selector,id descriptor,NSError *__autoreleasing *error){id queue=((RHGNew2)rhgOriginal(self,selector))(self,selector,descriptor,error);if(queue)rhgInstallQueue(queue,YES);return queue;}
static id rhgInstallDevice(id<MTLDevice>device) {
    if(!device)return nil;Class type=object_getClass(device);
    rhgHook(type,@selector(newCommandQueue),(IMP)rhgNewQueue0);
    rhgHook(type,@selector(newCommandQueueWithMaxCommandBufferCount:),(IMP)rhgNewQueueCount);
    rhgHook(type,@selector(newCommandQueueWithDescriptor:),(IMP)rhgNewQueue1);
    if(@available(macOS 26.0,*)){rhgHook(type,@selector(newMTL4CommandQueue),(IMP)rhgNewQueue0);rhgHook(type,@selector(newMTL4CommandQueueWithDescriptor:error:),(IMP)rhgNewQueue2);}
    return device;
}
// A removable device exposed directly by macOS is distinct from the
// OpenPCI renderer. Bind it only to the same registry ID as the RHG host.
static id<MTLDevice> rhgPinnedMetal;
static void rhgSelectAppleMetal(void){
    if(rhgWantsExternalMetal() || getenv("READY_NATIVE_METAL_REGISTRY_ID"))
        rhgFail(@"conflicting-metal-devices");
    unsetenv("READY_NATIVE_APPLE_METAL");
    rhgConnect();
    uint64_t wanted=rhgMetadataSnapshot().deviceRegistryID;
    for(id<MTLDevice> device in MTLCopyAllDevices()){
        if(device.registryID!=wanted || device.isRemovable || !device.hasUnifiedMemory ||
           ![device supportsFamily:MTLGPUFamilyApple1])continue;
        if(rhgPinnedMetal)rhgFail(@"ambiguous-apple-metal-id");
        rhgPinnedMetal=device;
    }
    if(!rhgPinnedMetal)rhgFail(@"requested-apple-metal-unavailable");
}
static void rhgSelectRemovableMetal(const char *text){
    if(!rhgRemoteLayerMode() || rhgWantsExternalMetal())
        rhgFail(@"removable-metal-needs-remote-layer");
    size_t n=strnlen(text,21);
    if(!n || n>20 || text[0]=='0')rhgFail(@"invalid-removable-metal-id");
    uint64_t wanted=0;
    for(size_t i=0;i<n;i++){
        unsigned digit=(unsigned)(text[i]-'0');
        if(digit>9 || wanted>(UINT64_MAX-digit)/10)rhgFail(@"invalid-removable-metal-id");
        wanted=wanted*10+digit;
    }
    unsetenv("READY_NATIVE_METAL_REGISTRY_ID");
    rhgConnect();
    if(rhgMetadataSnapshot().deviceRegistryID!=wanted)rhgFail(@"removable-metal-host-mismatch");
    for(id<MTLDevice> device in MTLCopyAllDevices()){
        if(device.registryID!=wanted || !device.isRemovable)continue;
        if(rhgPinnedMetal)rhgFail(@"ambiguous-removable-metal-id");
        rhgPinnedMetal=device;
    }
    if(!rhgPinnedMetal)rhgFail(@"requested-removable-metal-unavailable");
}
static id<MTLDevice>rhgDefaultDevice(void) __attribute__((ns_returns_retained));
static id<MTLDevice>rhgDefaultDevice(void){
#if defined(__arm64__)
    if(rhgExternalMetal)return RNMHostedDevice();
#endif
    return rhgInstallDevice(rhgPinnedMetal?:MTLCreateSystemDefaultDevice());
}
static NSArray<id<MTLDevice>>*rhgAllDevices(void) __attribute__((ns_returns_retained));
static NSArray<id<MTLDevice>>*rhgAllDevices(void){
#if defined(__arm64__)
    if(rhgExternalMetal)return @[RNMHostedDevice()];
#endif
    if(rhgPinnedMetal)return @[rhgInstallDevice(rhgPinnedMetal)];
    NSArray *devices=MTLCopyAllDevices();for(id device in devices)rhgInstallDevice(device);return devices;
}
// Older Metal titles can also enumerate devices via the observer API.
// Preserve the system observer token and narrow events to this session.
static NSArray<id<MTLDevice>> *rhgObservedDevices(id<NSObject> __strong *observer,
                                                   MTLDeviceNotificationHandler handler)
    __attribute__((ns_returns_retained));
static NSArray<id<MTLDevice>> *rhgObservedDevices(id<NSObject> __strong *observer,
                                                   MTLDeviceNotificationHandler handler){
    if(!rhgPinnedMetal && !rhgExternalMetal)return MTLCopyAllDevicesWithObserver(observer,handler);
    uint64_t registry=rhgPinnedMetal.registryID;
    (void)MTLCopyAllDevicesWithObserver(observer,^(id<MTLDevice> changed, MTLDeviceNotificationName event){
        if(registry && changed.registryID==registry && handler)handler(changed,event);
    });
    return rhgAllDevices();
}
#define RHG_INTERPOSE(replacement,original) __attribute__((used))static struct{const void *replace,*original;}rhg_interpose_##original __attribute__((section("__DATA,__interpose")))={(const void *)&replacement,(const void *)&original}
static FILE *rhgSystemPopen(const char *command,const char *mode){int handled=0;FILE *stream=RHGSystemQueryOpen(command,mode,&handled);return handled?stream:popen(command,mode);}
static int rhgSystemPclose(FILE *stream){int handled=0,result=RHGSystemQueryClose(stream,&handled);return handled?result:pclose(stream);}
RHG_INTERPOSE(rhgSystemPopen,popen);
RHG_INTERPOSE(rhgSystemPclose,pclose);
#import "RHGSessionScratch.h"
RHG_INTERPOSE(rhgDefaultDevice,MTLCreateSystemDefaultDevice);
RHG_INTERPOSE(rhgAllDevices,MTLCopyAllDevices);
RHG_INTERPOSE(rhgObservedDevices,MTLCopyAllDevicesWithObserver);
static CGError rhgPointerRequest(uint32_t operation,uint32_t action,double x,double y){
    rhgConnect();RHGRequest request={0};request.pointerAction=action;request.pointerX=x;request.pointerY=y;
    RHGReply reply=rhgExchange(operation,request);
    if(reply.status!=RHG_OK)return reply.pointerError?(CGError)reply.pointerError:kCGErrorInvalidOperation;
    return kCGErrorSuccess; // Authenticated virtual policy ACK; host owns physical capture.
}
static CGError rhgAssociateMouse(boolean_t connected){return rhgPointerRequest(RHG_POINTER_ASSOCIATE,connected?1:0,0,0);}
static CGError rhgWarpMouse(CGPoint point){
    // Native activation handlers often recenter the cursor. Ready keeps the
    // same game window, so defer that transient warp to the saved-position ACK.
    if(rhgRestoringOverlayFocus){if(rhgPointerTraceEnabled())fprintf(stderr,"{\"type\":\"guest-pointer-focus-warp-suppressed\",\"x\":%.6f,\"y\":%.6f}\n",point.x,point.y);return kCGErrorSuccess;}
    rhgConnect();RHGWindowMetadata metadata=rhgMetadataSnapshot();double x=(point.x-metadata.quartzX)/metadata.logicalWidth,y=(point.y-metadata.quartzY)/metadata.logicalHeight;
    if(!isfinite(x)||!isfinite(y)||x<0||x>1||y<0||y>1)return kCGErrorIllegalArgument;
    return rhgPointerRequest(RHG_POINTER_WARP,0,x,y); // Never move a physical cursor here.
}
static CGError rhgHideCursor(CGDirectDisplayID display){(void)display;return rhgPointerRequest(RHG_POINTER_CURSOR,RHG_CURSOR_HIDE,0,0);}
static CGError rhgShowCursor(CGDirectDisplayID display){(void)display;return rhgPointerRequest(RHG_POINTER_CURSOR,RHG_CURSOR_SHOW,0,0);}
static void rhgCursorHide(id type,SEL selector){(void)type;(void)selector;(void)rhgHideCursor(0);}
static void rhgCursorUnhide(id type,SEL selector){(void)type;(void)selector;(void)rhgShowCursor(0);}
static void rhgCursorUntilMove(id type,SEL selector,BOOL hidden){(void)type;(void)selector;(void)rhgPointerRequest(RHG_POINTER_CURSOR,hidden?RHG_CURSOR_HIDE_UNTIL_MOVE:RHG_CURSOR_CANCEL_UNTIL_MOVE,0,0);}
static BOOL rhgCursorHidden(id type,SEL selector){(void)type;(void)selector;return rhgVirtualHideCount>0||rhgVirtualHiddenUntilMove;}
RHG_INTERPOSE(rhgAssociateMouse,CGAssociateMouseAndMouseCursorPosition);
RHG_INTERPOSE(rhgWarpMouse,CGWarpMouseCursorPosition);
RHG_INTERPOSE(rhgHideCursor,CGDisplayHideCursor);
RHG_INTERPOSE(rhgShowCursor,CGDisplayShowCursor);

static RHGRequest rhgReadLayerConfiguration(CAMetalLayer *layer){
    CGSize size=layer.drawableSize;
    if(!isfinite(size.width)||!isfinite(size.height)||size.width<1||size.height<1||size.width>8192||size.height>8192)rhgFail(@"invalid-drawable-size");
    RHGRequest configure={0};configure.width=(uint32_t)size.width;configure.height=(uint32_t)size.height;
    configure.pixelFormat=(uint32_t)layer.pixelFormat;
    // RHG identifies the window's display device independently of the renderer.
    configure.deviceRegistryID=rhgExternalMetal?rhgMetadataSnapshot().deviceRegistryID:layer.device.registryID;
    configure.displaySyncEnabled=layer.displaySyncEnabled?1:0;
    return configure;
}
static RHGRequest rhgAdoptConfiguration(RHGRequest configure){
    configure.configurationGeneration=rhgConfigurationGeneration;
    if(!rhgConfigured || rhgConfiguredWidth!=configure.width || rhgConfiguredHeight!=configure.height ||
       rhgConfiguredFormat!=configure.pixelFormat || rhgConfiguredDevice!=configure.deviceRegistryID || rhgConfiguredDisplaySync!=configure.displaySyncEnabled) {
        RHGReply configuration=rhgExchange(RHG_CONFIGURE,configure);
        if(configuration.width!=configure.width||configuration.height!=configure.height||configuration.pixelFormat!=configure.pixelFormat||configuration.deviceRegistryID!=configure.deviceRegistryID||configuration.displaySyncEnabled>1||configuration.displaySyncEnabled!=configure.displaySyncEnabled||configuration.configurationGeneration!=rhgConfigurationGeneration+1)rhgFail(@"host-did-not-adopt-layer-configuration");
        rhgConfigurationGeneration=configuration.configurationGeneration;
        rhgConfiguredWidth=configure.width;rhgConfiguredHeight=configure.height;
        rhgConfiguredFormat=configure.pixelFormat;rhgConfiguredDevice=configure.deviceRegistryID;rhgConfiguredDisplaySync=configure.displaySyncEnabled;rhgConfigured=YES;
    }
    configure.configurationGeneration=rhgConfigurationGeneration;return configure;
}
static RHGRequest rhgAdoptLayerConfiguration(CAMetalLayer*layer){return rhgAdoptConfiguration(rhgReadLayerConfiguration(layer));}
// Owned only while rhgAcquisitionLock is held. A cached wrapper aliases the
// existing host surface; it does not retain a CAMetalDrawable or copy pixels.
@interface RHGImportedTextureEntry:NSObject
@property IOSurfaceRef surface;
@property(strong)id<MTLTexture> texture;
@property(strong)id<MTLDevice> device;
@property uint64_t generation,deviceID;
@property uint32_t surfaceID,width,height,pixelFormat;
@property MTLTextureUsage usage;
@property MTLStorageMode storageMode;
@property NSUInteger plane;
@end
@implementation RHGImportedTextureEntry
-(void)dealloc{if(_surface)CFRelease(_surface);}
@end
static NSMutableArray<RHGImportedTextureEntry*> *rhgImportedTextures;
static BOOL rhgTextureCacheEnabled(void){
    static BOOL enabled;static dispatch_once_t once;
    dispatch_once(&once,^{const char *value=getenv("RHG_TEXTURE_CACHE");enabled=value&&strcmp(value,"1")==0;});return enabled;
}
static void rhgClearImportedTextures(void){
    // Never take the acquisition lock from the presentation worker: CONFIGURE
    // drains credits before reaching this acquisition-owned cleanup.
    [rhgRenderLock lock];BOOL outstanding=rhgOutstandingFrames.count!=0;[rhgRenderLock unlock];
    if(outstanding)rhgFail(@"texture-cache-clear-with-outstanding-frames");
    [rhgImportedTextures removeAllObjects];
}
static id<MTLTexture> rhgTextureForSurface(id<MTLDevice>device,IOSurfaceRef surface,uint64_t generation,uint32_t width,uint32_t height,MTLPixelFormat format,MTLTextureUsage usage){
    BOOL enabled=rhgTextureCacheEnabled();uint32_t surfaceID=IOSurfaceGetID(surface);uint64_t deviceID=device.registryID;
    if(enabled){
        if(!rhgImportedTextures)rhgImportedTextures=[NSMutableArray new];
        for(NSUInteger i=0;i<rhgImportedTextures.count;i++){
            RHGImportedTextureEntry *entry=rhgImportedTextures[i];
            if(entry.surfaceID==surfaceID&&entry.generation==generation&&entry.device==device&&entry.deviceID==deviceID&&entry.width==width&&entry.height==height&&entry.pixelFormat==format&&entry.usage==usage&&entry.storageMode==MTLStorageModeShared&&entry.plane==0){
                [rhgImportedTextures removeObjectAtIndex:i];[rhgImportedTextures addObject:entry];return entry.texture;
            }
        }
    }
    MTLTextureDescriptor *descriptor=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:height mipmapped:NO];descriptor.storageMode=MTLStorageModeShared;descriptor.usage=usage;
    id<MTLTexture> texture=[device newTextureWithDescriptor:descriptor iosurface:surface plane:0];
    if(!texture||!texture.iosurface||IOSurfaceGetID(texture.iosurface)!=surfaceID)rhgFail(@"same-surface-metal-import-failed");
    BOOL fallback=NO;
    if(enabled){
        if(rhgImportedTextures.count>=3){
            NSUInteger victim=NSNotFound;[rhgRenderLock lock];
            for(NSUInteger i=0;i<rhgImportedTextures.count;i++){
                BOOL active=NO;id<MTLTexture> cached=rhgImportedTextures[i].texture;
                for(RHGDrawable *frame in rhgOutstandingFrames)if(frame.texture==cached){active=YES;break;}
                if(!active){victim=i;break;}
            }
            [rhgRenderLock unlock];if(victim!=NSNotFound)[rhgImportedTextures removeObjectAtIndex:victim];else fallback=YES;
        }
        if(!fallback){RHGImportedTextureEntry *entry=[RHGImportedTextureEntry new];entry.surface=(IOSurfaceRef)CFRetain(surface);entry.texture=texture;entry.device=device;entry.surfaceID=surfaceID;entry.generation=generation;entry.deviceID=deviceID;entry.width=width;entry.height=height;entry.pixelFormat=format;entry.usage=usage;entry.storageMode=MTLStorageModeShared;entry.plane=0;[rhgImportedTextures addObject:entry];}
    }
    return texture;
}
static IOSurfaceRef rhgValidatedAcquireSurface(CAMetalLayer *layer,RHGReply reply,RHGRequest configure){
    IOSurfaceRef surface=IOSurfaceLookupFromMachPort(reply.port.name);mach_port_deallocate(mach_task_self(),reply.port.name);
    if(!surface||IOSurfaceGetID(surface)!=reply.surfaceID||reply.window!=rhgMetadataSnapshot().window||reply.pixelFormat!=layer.pixelFormat||reply.width!=configure.width||reply.height!=configure.height||reply.deviceRegistryID!=configure.deviceRegistryID||IOSurfaceGetWidth(surface)!=reply.width||IOSurfaceGetHeight(surface)!=reply.height)rhgFail(@"host-surface-metadata-mismatch");
    return surface;
}
#if defined(__arm64__)
// A Ready device is not a native Metal driver object. Keep it on the logical
// layer, never hand it to the system drawable allocator.
static char rhgLayerRendererKey;
static void rhgSetLayerRenderer(CAMetalLayer *layer,SEL selector,id<MTLDevice> device) {
    if(device==RNMHostedDevice()){
        objc_setAssociatedObject(layer,&rhgLayerRendererKey,device,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return;
    }
    objc_setAssociatedObject(layer,&rhgLayerRendererKey,nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    ((void(*)(id,SEL,id))rhgOriginal(layer,selector))(layer,selector,device);
}
static id<MTLDevice> rhgLayerRenderer(CAMetalLayer *layer,SEL selector) {
    return objc_getAssociatedObject(layer,&rhgLayerRendererKey) ?: ((id(*)(id,SEL))rhgOriginal(layer,selector))(layer,selector);
}
#endif
static id<MTLTexture> rhgNativeTarget(CAMetalLayer *layer,uint32_t width,uint32_t height,MTLTextureUsage usage){
    MTLTextureDescriptor *descriptor=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:layer.pixelFormat
        width:width height:height mipmapped:NO];
    descriptor.storageMode=MTLStorageModePrivate;
    descriptor.usage=usage;
    id<MTLTexture> target=[layer.device newTextureWithDescriptor:descriptor];
    if(!target)rhgFail(@"native-metal-drawable-allocation-failed");
    return target;
}
// Own one private VRAM texture for each drawable in the host's swapchain.
// RHG_ACQUIRE grants the same surface again only after its previous present
// retired. This keeps image identity stable across PyroWave's frame contexts.
// Reconfiguration drains the current generation before purging the pool.
static id<MTLTexture> rhgNativeSurfaceTarget(CAMetalLayer *layer,RHGReply reply,MTLTextureUsage usage){
    if(!rhgImportedTextures)rhgImportedTextures=[NSMutableArray array];
    for(RHGImportedTextureEntry *entry in rhgImportedTextures){
        if(entry.generation==reply.configurationGeneration && entry.surfaceID==reply.surfaceID &&
            entry.device==layer.device && entry.pixelFormat==layer.pixelFormat &&
            entry.width==reply.width && entry.height==reply.height && entry.usage==usage)
            return entry.texture;
    }
    RHGImportedTextureEntry *entry=[RHGImportedTextureEntry new];
    entry.generation=reply.configurationGeneration;
    entry.surfaceID=reply.surfaceID;
    entry.width=reply.width;
    entry.height=reply.height;
    entry.device=layer.device;
    entry.pixelFormat=layer.pixelFormat;
    entry.usage=usage;
    entry.texture=rhgNativeTarget(layer,reply.width,reply.height,usage);
    // Include the surface retained by the compositor for display.
    if(rhgImportedTextures.count>=RHG_MAX_FRAMES_IN_FLIGHT+1)[rhgImportedTextures removeObjectAtIndex:0];
    [rhgImportedTextures addObject:entry];
    return entry.texture;
}
static id rhgNextDrawable(CAMetalLayer *layer,SEL selector) {
    (void)selector;rhgConnect();
    if(!layer.device || !rhgFormat(layer.pixelFormat))rhgFail(@"unsupported-layer-device-or-format");
#if defined(__arm64__)
    if(rhgExternalMetal && !RNMConnected())rhgFail(@"native-metal-disconnected");
    if(rhgExternalMetal && RNMPyrowave() && layer.pixelFormat!=MTLPixelFormatBGRA8Unorm)
        rhgFail(@"pyrowave-needs-bgra8");
    if(rhgExternalMetal && (layer.device!=RNMHostedDevice() ||
       (layer.pixelFormat!=MTLPixelFormatBGRA8Unorm && layer.pixelFormat!=MTLPixelFormatBGRA8Unorm_sRGB)))
        rhgFail(@"native-metal-needs-ready-device-and-bgra8");
#endif
    if(rhgGameLayer && rhgGameLayer!=layer)rhgFail(@"multiple-swapchain-layers");
    rhgGameLayer=layer;
    if(!rhgExternalMetal)rhgInstallDevice(layer.device);
    pthread_mutex_lock(&rhgAcquisitionLock);
    RHGRequest wanted=rhgReadLayerConfiguration(layer);
    MTLTextureUsage usage=MTLTextureUsageRenderTarget;
    if(!layer.framebufferOnly)usage|=MTLTextureUsageShaderRead|MTLTextureUsageShaderWrite;
    // A frame comes back only with the host's answer, so this outlasts that wait
    // and lets the reply path name what went wrong.
    dispatch_time_t deadline=dispatch_time(DISPATCH_TIME_NOW,(int64_t)(RHG_REPLY_TOTAL_MS+5000)*NSEC_PER_MSEC);
#if defined(__arm64__)
    if(rhgExternalMetal && RNMExternalDisplay()){
        if(wanted.pixelFormat!=MTLPixelFormatBGRA8Unorm || (uint64_t)wanted.width*wanted.height>33554432)
            rhgFail(@"native-display-needs-bgra8");
        if(dispatch_semaphore_wait(rhgFrameAvailable,deadline))rhgFail(@"native-display-frame-deadline");
        RHGDrawable *drawable=[RHGDrawable new];
        drawable.displayCredit=rhgFrameAvailable;
        drawable.texture=rhgNativeTarget(layer,wanted.width,wanted.height,usage);
        drawable.layer=layer;
        drawable.frameID=++rhgFrames;
        pthread_mutex_unlock(&rhgAcquisitionLock);
        return drawable;
    }
#endif
    BOOL changed=!rhgConfigured||rhgConfiguredWidth!=wanted.width||rhgConfiguredHeight!=wanted.height||rhgConfiguredFormat!=wanted.pixelFormat||rhgConfiguredDevice!=wanted.deviceRegistryID||rhgConfiguredDisplaySync!=wanted.displaySyncEnabled;
    unsigned needed=changed?rhgFrameDepth:1;
#if defined(__arm64__)
    const uint64_t beginWaitNS=RNPNow();
#endif
    for(unsigned i=0;i<needed;i++)if(dispatch_semaphore_wait(rhgFrameAvailable,deadline))rhgFail(@"outstanding-frame-deadline");
#if defined(__arm64__)
    const uint64_t endWaitNS=RNPNow();
#endif
    if(changed)rhgClearImportedTextures();
    RHGRequest configure=rhgAdoptConfiguration(wanted);
    for(unsigned i=1;i<needed;i++)dispatch_semaphore_signal(rhgFrameAvailable);
    RHGReply reply=rhgExchange(RHG_ACQUIRE,(RHGRequest){.configurationGeneration=rhgConfigurationGeneration});
    if(reply.configurationGeneration!=rhgConfigurationGeneration)rhgFail(@"acquire-generation-changed");
#if defined(__arm64__)
    if(rhgExternalMetal)RNPRecord(6,beginWaitNS,RNPNow(),reply.frameID,endWaitNS,needed,0);
#endif
    IOSurfaceRef surface=rhgValidatedAcquireSurface(layer,reply,configure);
    // The validated exchange already published the coherent host metadata.
    id<MTLTexture>texture=rhgExternalMetal?rhgNativeSurfaceTarget(layer,reply,usage)
        :rhgTextureForSurface(layer.device,surface,reply.configurationGeneration,reply.width,reply.height,layer.pixelFormat,usage);
    RHGDrawable *drawable=[RHGDrawable new];drawable.texture=texture;drawable.layer=layer;drawable.importedSurface=surface;
    if(!rhgExternalMetal){
      if(@available(macOS 15.0,*)) {
        MTLResidencySetDescriptor *residencyDescriptor=[MTLResidencySetDescriptor new];residencyDescriptor.initialCapacity=1;
        id<MTLResidencySet> residency=[layer.device newResidencySetWithDescriptor:residencyDescriptor error:nil];
        if(!residency)rhgFail(@"imported-texture-residency-unavailable");
        [residency addAllocation:texture];[residency commit];[residency requestResidency];
        drawable.importedResidency=residency;
      }
    }
    drawable.frameID=reply.frameID;drawable.surfaceID=reply.surfaceID;drawable.generation=reply.configurationGeneration;rhgRegisterDrawable(drawable);rhgFrames++;pthread_mutex_unlock(&rhgAcquisitionLock);return drawable;
}
// Opt-in remote-layer transport. CoreAnimation owns the native drawable pool
// and presentation timeline; this module never imports or substitutes textures.
static RHGRemoteContext *rhgRemoteContext;
static NSRecursiveLock *rhgRemoteLock;
static IMP rhgRemoteOriginalNext,rhgRemoteOriginalUpdate,rhgRemoteOriginalInit;
@class RHGOverlayBlurRenderer;
static _Atomic bool rhgRemoteFirstArmed,rhgRemoteFirstSent;

static char rhgOverlayBlurDrawablesKey;
static char rhgOverlayBlurCommandEpochKey;
static Class rhgOverlayBlurCommandClass;
static RHGOverlayBlurRenderer *rhgOverlayBlurRenderer;
static id<MTLCommandQueue> rhgOverlayBlurProbeQueue;
static void rhgOverlayBlurPresent(id,SEL,id);
static void rhgOverlayBlurPresentTimed(id,SEL,id,double);
static void rhgOverlayBlurCommit(id,SEL);

#include "ReadyOverlayBlurRenderer.inc"

static BOOL rhgOverlayBlurEpochIsCurrent(uint64_t epoch){
    return epoch&&atomic_load_explicit(&rhgOverlayEpoch,memory_order_acquire)==epoch
        &&atomic_load_explicit(&rhgOverlayGPUBlurRequested,memory_order_acquire);
}
static BOOL rhgOverlayBlurCanRender(RHGOverlayBlurRenderer *renderer){
    return renderer&&renderer.overlayEpoch==atomic_load_explicit(&rhgOverlayEpoch,memory_order_acquire)
        &&(atomic_load_explicit(&rhgOverlayGPUBlurRequested,memory_order_acquire)||renderer.fadingOut);
}
static void rhgOverlayBlurAcknowledge(uint32_t contextID,uint64_t epoch){
    dispatch_async(rhgGPUCompletionWorker(),^{
        if(!rhgOverlayBlurEpochIsCurrent(epoch))return;
        RHGReply reply=rhgExchange(RHG_REMOTE_BLUR_READY,(RHGRequest){.surfaceID=contextID,.frameID=epoch});
        if(reply.status!=RHG_OK&&reply.status!=RHG_REJECTED)fprintf(stderr,"{\"type\":\"ready-gpu-blur-ack\",\"accepted\":false}\n");
    });
}
static NSMutableArray *rhgOverlayBlurDrawables(id<MTLCommandBuffer> command,BOOL create){
    NSMutableArray *items=objc_getAssociatedObject(command,&rhgOverlayBlurDrawablesKey);
    if(!items&&create){items=[NSMutableArray array];objc_setAssociatedObject(command,&rhgOverlayBlurDrawablesKey,items,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}return items;
}
static void rhgOverlayBlurRecord(id<MTLCommandBuffer> command,id<CAMetalDrawable> drawable){
    [rhgHookLock lock];RHGOverlayBlurRenderer *renderer=rhgOverlayBlurRenderer;[rhgHookLock unlock];
    if(!drawable||!rhgOverlayBlurCanRender(renderer))return;
    uint64_t epoch=atomic_load_explicit(&rhgOverlayEpoch,memory_order_acquire);
    if([objc_getAssociatedObject(command,&rhgOverlayBlurCommandEpochKey) unsignedLongLongValue]!=epoch){
        objc_setAssociatedObject(command,&rhgOverlayBlurDrawablesKey,nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        objc_setAssociatedObject(command,&rhgOverlayBlurCommandEpochKey,@(epoch),OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    NSMutableArray *items=rhgOverlayBlurDrawables(command,YES);for(id<CAMetalDrawable> existing in items)if(existing==drawable)return;
    if(items.count<4)[items addObject:drawable];
}
static void rhgOverlayBlurPresent(id command,SEL selector,id drawable){
    rhgOverlayBlurRecord(command,drawable);IMP original=rhgOriginal(command,selector);if(original)((void(*)(id,SEL,id))original)(command,selector,drawable);
}
static void rhgOverlayBlurPresentTimed(id command,SEL selector,id drawable,double time){
    rhgOverlayBlurRecord(command,drawable);IMP original=rhgOriginal(command,selector);if(original)((void(*)(id,SEL,id,double))original)(command,selector,drawable,time);
}
static void rhgOverlayBlurCommit(id command,SEL selector){
    uint64_t commandEpoch=[objc_getAssociatedObject(command,&rhgOverlayBlurCommandEpochKey) unsignedLongLongValue];
    objc_setAssociatedObject(command,&rhgOverlayBlurCommandEpochKey,nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    NSArray<id<CAMetalDrawable>> *items=[rhgOverlayBlurDrawables(command,NO) copy];objc_setAssociatedObject(command,&rhgOverlayBlurDrawablesKey,nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [rhgHookLock lock];RHGOverlayBlurRenderer *renderer=rhgOverlayBlurRenderer;[rhgHookLock unlock];
    if(commandEpoch&&renderer&&commandEpoch>=renderer.minimumCommandEpoch&&commandEpoch<=renderer.overlayEpoch&&rhgOverlayBlurCanRender(renderer)){
        for(id<CAMetalDrawable> drawable in items){
            BOOL encoded=[renderer encodeOn:command drawable:drawable];
            if(encoded){
                static _Atomic bool logged;
                bool expected=false;if(atomic_compare_exchange_strong(&logged,&expected,true))fprintf(stderr,"{\"type\":\"ready-gpu-blur\",\"state\":\"encoded\",\"kernel\":\"MPS-low-resolution\"}\n");
                RHGOverlayBlurAcknowledgement *ack=renderer.acknowledgement;
                if(ack&&commandEpoch==ack.epoch&&rhgOverlayBlurEpochIsCurrent(ack.epoch)&&!atomic_exchange(&ack->armed,true)){
                    uint32_t contextID=rhgRemoteContext.contextId;
                    uint64_t epoch=ack.epoch;
                    [drawable addPresentedHandler:^(id<MTLDrawable> presented){
                        if(!rhgOverlayBlurEpochIsCurrent(epoch))return;
                        double time=presented.presentedTime;
                        if(!isfinite(time)||time<=0){atomic_store(&ack->armed,false);return;}
                        if(!atomic_exchange(&ack->sent,true))rhgOverlayBlurAcknowledge(contextID,epoch);
                    }];
                }
            }else{
                static _Atomic bool loggedUnavailable;
                bool expected=false;if(atomic_compare_exchange_strong(&loggedUnavailable,&expected,true))fprintf(stderr,"{\"type\":\"ready-gpu-blur\",\"state\":\"unsupported-drawable\"}\n");
            }
        }
    }
    if(ReadyMetricsGetMode() == READY_METRICS_MODE_HUD && items.count > 0){
        for(id<CAMetalDrawable> drawable in items){
            if(!drawable.layer.framebufferOnly && drawable.texture){
                rmSetupHudMetal([command device]);
                rmEncodeHudOnTarget(command, drawable.texture);
            }
        }
    }
    IMP original=rhgOriginal(command,selector);if(original)((void(*)(id,SEL))original)(command,selector);
}
static void rhgRestoreOverlayBlurHooks(void){
    Class type=rhgOverlayBlurCommandClass;if(!type)return;
    struct Hook{SEL selector;IMP implementation;} hooks[]={{@selector(presentDrawable:),(IMP)rhgOverlayBlurPresent},{@selector(presentDrawable:atTime:),(IMP)rhgOverlayBlurPresentTimed},{@selector(presentDrawable:afterMinimumDuration:),(IMP)rhgOverlayBlurPresentTimed},{@selector(commit),(IMP)rhgOverlayBlurCommit}};
    [rhgHookLock lock];for(unsigned i=0;i<sizeof(hooks)/sizeof(hooks[0]);i++){
        NSString *key=[NSString stringWithFormat:@"%p:%s",type,sel_getName(hooks[i].selector)];IMP original=[rhgOriginals[key] pointerValue];Method method=class_getInstanceMethod(type,hooks[i].selector);
        if(original&&method&&method_getImplementation(method)==hooks[i].implementation)method_setImplementation(method,original);
    }rhgOverlayBlurCommandClass=nil;rhgOverlayBlurProbeQueue=nil;rhgOverlayBlurRenderer=nil;[rhgHookLock unlock];
}
static BOOL rhgArmOverlayBlurHooks(Class type){
    struct Hook{SEL selector;IMP implementation;} hooks[]={{@selector(presentDrawable:),(IMP)rhgOverlayBlurPresent},{@selector(presentDrawable:atTime:),(IMP)rhgOverlayBlurPresentTimed},{@selector(presentDrawable:afterMinimumDuration:),(IMP)rhgOverlayBlurPresentTimed},{@selector(commit),(IMP)rhgOverlayBlurCommit}};
    rhgOverlayBlurCommandClass=type;
    for(unsigned i=0;i<sizeof(hooks)/sizeof(hooks[0]);i++)rhgHook(type,hooks[i].selector,hooks[i].implementation);
    for(unsigned i=0;i<sizeof(hooks)/sizeof(hooks[0]);i++){
        Method method=class_getInstanceMethod(type,hooks[i].selector);
        if(!method||method_getImplementation(method)!=hooks[i].implementation){rhgRestoreOverlayBlurHooks();return NO;}
    }
    return YES;
}
static void rhgReceiveOverlayState(RHGInput input){
    if(input.keyCode>1||input.button>1||!input.modifiers)rhgFail(@"invalid-overlay-state");
    uint64_t epoch=input.modifiers;
    if(epoch<=atomic_load_explicit(&rhgOverlayEpoch,memory_order_acquire))return;
    BOOL enabled=input.keyCode!=0&&input.button==1;
    [rhgHookLock lock];
    if(rhgOverlayBlurRenderer)[rhgOverlayBlurRenderer adoptEpoch:epoch opening:enabled];
    atomic_store_explicit(&rhgOverlayEpoch,epoch,memory_order_release);
    atomic_store_explicit(&rhgOverlayRequested,input.keyCode!=0,memory_order_release);
    atomic_store_explicit(&rhgOverlayGPUBlurRequested,enabled,memory_order_release);
    [rhgHookLock unlock];
    dispatch_async(dispatch_get_main_queue(),^{rhgConfigureOverlayGPUBlur(enabled,epoch);});
}
static void rhgFinishOverlayBlurClose(uint64_t epoch,RHGOverlayBlurRenderer *renderer,double time){
    if(epoch!=atomic_load(&rhgOverlayEpoch)||atomic_load(&rhgOverlayGPUBlurRequested)||atomic_load(&rhgOverlayRequested)||rhgOverlayBlurRenderer!=renderer||[renderer opacityAt:time]>0.00001)return;
    rhgRestoreOverlayBlurHooks();
    fprintf(stderr,"{\"type\":\"ready-gpu-blur\",\"state\":\"disarmed\",\"epoch\":%llu}\n",(unsigned long long)epoch);
}
static void rhgReceiveOverlayAnimation(RHGInput input){
    if(input.keyCode>1||!input.modifiers||!isfinite(input.timestamp)||input.timestamp<=0||!isfinite(input.x)||input.x<0||input.x>1||!isfinite(input.deltaX)||input.deltaX<=0||input.deltaX>2)rhgFail(@"invalid-overlay-animation");
    uint64_t epoch=input.modifiers;if(epoch<atomic_load(&rhgOverlayEpoch))return;
    RHGOverlayTransition timeline={input.x,input.keyCode?1:0,input.timestamp,input.deltaX};
    [rhgHookLock lock];atomic_store(&rhgOverlayEpoch,epoch);atomic_store(&rhgOverlayGPUBlurRequested,input.keyCode!=0);
    if(rhgOverlayBlurRenderer)[rhgOverlayBlurRenderer setTimeline:timeline epoch:epoch];[rhgHookLock unlock];
    fprintf(stderr,"{\"type\":\"ready-gpu-blur-clock\",\"epoch\":%llu,\"start\":%.9f,\"duration\":%.9f,\"from\":%.9f,\"to\":%.0f}\n",(unsigned long long)epoch,timeline.began,timeline.duration,timeline.from,timeline.to);
    dispatch_async(dispatch_get_main_queue(),^{
        if(epoch!=atomic_load(&rhgOverlayEpoch))return;
        rhgConfigureOverlayGPUBlur(input.keyCode!=0,epoch);
        [rhgHookLock lock];if(rhgOverlayBlurRenderer&&rhgOverlayBlurRenderer.overlayEpoch==epoch)[rhgOverlayBlurRenderer setTimeline:timeline epoch:epoch];[rhgHookLock unlock];
    });
}
static void rhgConfigureOverlayGPUBlur(BOOL enabled,uint64_t epoch){
    if(epoch!=atomic_load_explicit(&rhgOverlayEpoch,memory_order_acquire))return;
    if(!enabled){
        RHGOverlayBlurRenderer *renderer=rhgOverlayBlurRenderer;
        if(!renderer||!rhgOverlayBlurCommandClass){rhgRestoreOverlayBlurHooks();return;}
        if(!atomic_load(&rhgOverlayRequested)&&[renderer opacityAt:CACurrentMediaTime()]<=0.00001){rhgFinishOverlayBlurClose(epoch,renderer,CACurrentMediaTime());return;}
        if(renderer.overlayEpoch!=epoch||!renderer.fadingOut)[renderer retargetVisible:NO epoch:epoch time:CACurrentMediaTime()];
        double wait=fmax(.01,[renderer transitionEndTime]-CACurrentMediaTime()+.02);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(wait*NSEC_PER_SEC)),dispatch_get_main_queue(),^{rhgFinishOverlayBlurClose(epoch,renderer,CACurrentMediaTime());});
        return;
    }
    if(!rhgOverlayBlurEpochIsCurrent(epoch)||!rhgRemoteLayerMode()||!rhgGameLayer)return;
    if(rhgOverlayBlurRenderer&&rhgOverlayBlurRenderer.overlayEpoch==epoch){fprintf(stderr,"{\"type\":\"ready-gpu-blur\",\"state\":\"armed\",\"epoch\":%llu,\"transition\":true}\n",(unsigned long long)epoch);return;}
    rhgRestoreOverlayBlurHooks();
    CAMetalLayer *layer=rhgGameLayer;id<MTLDevice> device=layer.device;
    if(!device||layer.framebufferOnly){fprintf(stderr,"{\"type\":\"ready-gpu-blur\",\"state\":\"framebuffer-only\"}\n");return;}
    RHGOverlayBlurRenderer *renderer=[[RHGOverlayBlurRenderer alloc]initWithDevice:device format:layer.pixelFormat];
    id<MTLCommandQueue> queue=[device newCommandQueue];id<MTLCommandBuffer> probe=[queue commandBuffer];Class type=probe?object_getClass(probe):Nil;
    if(!renderer||!type){fprintf(stderr,"{\"type\":\"ready-gpu-blur\",\"state\":\"renderer-unavailable\"}\n");return;}
    if(!rhgOverlayBlurEpochIsCurrent(epoch))return;
    [renderer adoptEpoch:epoch opening:YES];
    [rhgHookLock lock];rhgOverlayBlurRenderer=renderer;rhgOverlayBlurProbeQueue=queue;[rhgHookLock unlock];
    if(!rhgArmOverlayBlurHooks(type)){fprintf(stderr,"{\"type\":\"ready-gpu-blur\",\"state\":\"hooks-unavailable\"}\n");return;}
    fprintf(stderr,"{\"type\":\"ready-gpu-blur\",\"state\":\"armed\",\"epoch\":%llu,\"sampleSize\":\"at-most-640px\"}\n",(unsigned long long)epoch);
    uint32_t contextID=rhgRemoteContext.contextId;
    dispatch_async(rhgGPUCompletionWorker(),^{
        if(!rhgOverlayBlurEpochIsCurrent(epoch))return;
        (void)rhgExchange(RHG_REMOTE_BLUR_PREPARED,(RHGRequest){.surfaceID=contextID,.frameID=epoch});
    });
}
enum {RHG_REMOTE_STARTUP_LIMIT=128,RHG_REMOTE_UNTIMED_FRAMES=30,RHG_REMOTE_STARTUP_SECONDS=15,RHG_REMOTE_TRACE_LIMIT=8};
static _Atomic unsigned rhgRemoteObserved,rhgRemoteCallbacks,rhgRemoteUntimed;
static char rhgRemoteDrawableMarker;
static id rhgRemoteNextDrawable(CAMetalLayer *layer,SEL selector);
static id rhgRemoteUpdateDrawable(CAMetalDisplayLinkUpdate *update,SEL selector);
static id rhgRemoteDisplayLinkInit(id self __attribute__((ns_consumed)),SEL selector,CAMetalLayer *layer) __attribute__((ns_returns_retained));
static void rhgRemoteRestore(Method method,IMP ours,IMP original){
    if(method&&original&&method_getImplementation(method)==ours)method_setImplementation(method,original);
}
static void rhgRemoteRestoreObservers(void){
    if(ReadyMetricsGetMode() != READY_METRICS_MODE_DISABLED){
        rhgRemoteRestore(class_getInstanceMethod(CAMetalDisplayLink.class,@selector(initWithMetalLayer:)),(IMP)rhgRemoteDisplayLinkInit,rhgRemoteOriginalInit);
        return;
    }
    rhgRemoteRestore(class_getInstanceMethod(CAMetalLayer.class,@selector(nextDrawable)),(IMP)rhgRemoteNextDrawable,rhgRemoteOriginalNext);
    rhgRemoteRestore(class_getInstanceMethod(CAMetalDisplayLinkUpdate.class,@selector(drawable)),(IMP)rhgRemoteUpdateDrawable,rhgRemoteOriginalUpdate);
    rhgRemoteRestore(class_getInstanceMethod(CAMetalDisplayLink.class,@selector(initWithMetalLayer:)),(IMP)rhgRemoteDisplayLinkInit,rhgRemoteOriginalInit);
}
// AppKit draws fixed-size SwiftUI content in its original logical coordinates.
// Apply one presentation transform only when the host or source changes.
// This preserves the drawable resolution as well as native SwiftUI overlays.
static void rhgLayoutCocoaRoot(CALayer *root) {
    if(!NSThread.isMainThread || !rhgCocoaWindow)return;
    CGSize source=root.bounds.size, target=rhgContentRect().size;
    if(!(source.width>0 && source.height>0 && target.width>0 && target.height>0))return;
    CGFloat scale=MIN(target.width/source.width,target.height/source.height);
    if(!isfinite(scale)||scale<=0)return;
    CGPoint anchor=root.anchorPoint;
    CGPoint position=CGPointMake(target.width*0.5+(anchor.x-0.5)*source.width*scale,
                                  target.height*0.5+(anchor.y-0.5)*source.height*scale);
    CATransform3D transform=CATransform3DMakeScale(scale,scale,1);
    if(CGPointEqualToPoint(root.position,position)&&CATransform3DEqualToTransform(root.transform,transform))return;
    [CATransaction begin];[CATransaction setDisableActions:YES];
    root.transform=transform;root.position=position;
    [CATransaction commit];
}
static void rhgRemoteAttach(CAMetalLayer *layer){
    if(!layer)rhgFail(@"remote-layer-missing-native-layer");
    [rhgRemoteLock lock];
    if(rhgGameLayer&&rhgGameLayer!=layer){[rhgRemoteLock unlock];rhgFail(@"multiple-swapchain-layers");}
    rhgGameLayer=layer;
    // Retain the existing game-owned tree, preserving its Metal sublayers and
    // native presentation objects. Never remove the layer from its superlayer.
    CALayer *root=layer;while(root.superlayer)root=root.superlayer;
    rhgLayoutCocoaRoot(root);
    if(!rhgRemoteContext){
        rhgConnect();Class cls=NSClassFromString(@"CAContext");
        if(!cls||![cls respondsToSelector:@selector(remoteContextWithOptions:)]||![cls respondsToSelector:@selector(setAllowsCGSConnections:)])rhgFail(@"remote-layer-system-api-unavailable");
        [(id)cls setAllowsCGSConnections:NO];
        NSString * __unsafe_unretained const *option=(NSString * __unsafe_unretained const*)dlsym(RTLD_DEFAULT,"kCAContextCIFilterBehavior");
        rhgRemoteContext=[(id)cls remoteContextWithOptions:option?@{*option:@"ignore"}:@{}];
        if(!rhgRemoteContext||!rhgRemoteContext.contextId)rhgFail(@"remote-layer-context-unavailable");
        rhgRemoteContext.layer=root;[CATransaction flush];
        RHGReply attached=rhgExchange(RHG_REMOTE_ATTACH,(RHGRequest){.surfaceID=rhgRemoteContext.contextId});
        if(attached.surfaceID!=rhgRemoteContext.contextId)rhgFail(@"remote-layer-context-ack-mismatch");
    }else if(rhgRemoteContext.layer!=root){rhgRemoteContext.layer=root;[CATransaction flush];}
    [rhgRemoteLock unlock];
}
static id rhgRemoteNumber(double value){return isfinite(value)?@(value):NSNull.null;}
static NSDictionary *rhgRemoteGeometry(unsigned count){
    if(!rhgRemoteTraceEnabled())return nil;
    NSMutableArray *chain=[NSMutableArray new];
    for(CALayer *layer=rhgGameLayer;layer&&chain.count<8;layer=layer.superlayer){
        CGRect bounds=layer.bounds,frame=layer.frame;CGPoint position=layer.position,anchor=layer.anchorPoint;
        [chain addObject:@{@"class":rhgSafeMetadata(class_getName(object_getClass(layer)))?:@"unavailable",
            @"bounds":@[rhgRemoteNumber(bounds.origin.x),rhgRemoteNumber(bounds.origin.y),rhgRemoteNumber(bounds.size.width),rhgRemoteNumber(bounds.size.height)],
            @"frame":@[rhgRemoteNumber(frame.origin.x),rhgRemoteNumber(frame.origin.y),rhgRemoteNumber(frame.size.width),rhgRemoteNumber(frame.size.height)],
            @"position":@[rhgRemoteNumber(position.x),rhgRemoteNumber(position.y)],@"anchor":@[rhgRemoteNumber(anchor.x),rhgRemoteNumber(anchor.y)],
            @"opacity":rhgRemoteNumber(layer.opacity),@"hidden":@(layer.hidden),@"masksToBounds":@(layer.masksToBounds),@"contentsScale":rhgRemoteNumber(layer.contentsScale),@"geometryFlipped":@(layer.geometryFlipped)}];
    }
    CGSize drawableSize=rhgGameLayer.drawableSize;
    return @{@"type":@"hosted-remote-startup",@"schema":@1,@"observation":@(count+1),@"layerChain":chain,@"drawableSize":@[rhgRemoteNumber(drawableSize.width),rhgRemoteNumber(drawableSize.height)]};
}
static void rhgRemoteWriteGeometry(NSDictionary *geometry){
    if(!geometry)return;int output=atomic_load(&rhgTraceOutputFD);if(output<0)return;
    // Trace-only startup diagnostics must survive the deliberate refusal path's
    // _exit. At most eight bounded rows are written before normal gameplay;
    // no diagnostic write occurs in the native frame loop after handoff.
    NSData *json=[NSJSONSerialization dataWithJSONObject:geometry options:NSJSONWritingSortedKeys error:nil];
    if(json&&json.length<=16384){NSMutableData *line=[json mutableCopy];[line appendBytes:"\n" length:1];rhgTraceWriteLine(output,line);}
}
static void rhgRemoteTraceConstructor(void){
    if(!rhgRemoteTraceEnabled())return;
    int output=atomic_load(&rhgTraceOutputFD);struct stat value={0};BOOL valid=output>=0&&fstat(output,&value)==0;
    NSDictionary *row=@{@"type":@"hosted-remote-trace-status",@"schema":@1,@"enabled":@YES,@"sinkAvailable":@(valid),@"sinkRegularFile":@(valid&&S_ISREG(value.st_mode)),@"sinkCloseOnExec":@(output>=0&&(fcntl(output,F_GETFD)&FD_CLOEXEC)!=0)};
    NSData *json=[NSJSONSerialization dataWithJSONObject:row options:NSJSONWritingSortedKeys error:nil];
    if(json&&json.length<=1024){NSMutableData *line=[json mutableCopy];[line appendBytes:"\n" length:1];rhgTraceWriteLine(output>=0?output:STDERR_FILENO,line);}
}
static void rhgRemoteObserveDrawable(id<CAMetalDrawable>drawable){
    BOOL startup=!atomic_load(&rhgRemoteFirstSent);
    if(!drawable||(!startup&&ReadyMetricsGetMode()==READY_METRICS_MODE_DISABLED))return;
    // DisplayLink/update getters can return the same native drawable repeatedly.
    // Count its object+drawableID once, rather than charging each getter read
    // against the bounded startup-frame budget. No drawable is retained here.
    @synchronized(drawable){
        NSNumber *observed=objc_getAssociatedObject(drawable,&rhgRemoteDrawableMarker);
        uint64_t identity=drawable.drawableID;
        if(observed&&observed.unsignedLongLongValue==identity)return;
        objc_setAssociatedObject(drawable,&rhgRemoteDrawableMarker,@(identity),OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    unsigned count=startup?atomic_fetch_add(&rhgRemoteObserved,1):RHG_REMOTE_STARTUP_LIMIT;
    if(count>=RHG_REMOTE_STARTUP_LIMIT){
        if(ReadyMetricsGetMode()!=READY_METRICS_MODE_DISABLED){
            [drawable addPresentedHandler:^(id<MTLDrawable> d){ ReadyMetricsRecordPresented(d.presentedTime,0); }];
        }
        return;
    }
    atomic_store(&rhgRemoteFirstArmed,true);
    if(count==0)dispatch_after(dispatch_time(DISPATCH_TIME_NOW,RHG_REMOTE_STARTUP_SECONDS*NSEC_PER_SEC),rhgGPUCompletionWorker(),^{
        if(!atomic_load(&rhgRemoteFirstSent)){rhgRemoteRestoreObservers();rhgFail(@"remote-layer-presented-startup-timeout");}
    });
    id<MTLTexture> texture=drawable.texture;
    if(!texture||!texture.width||!texture.height||texture.width>8192||texture.height>8192||!rhgFormat(texture.pixelFormat)||!texture.device.registryID)rhgFail(@"remote-layer-invalid-native-drawable");
    // Compile immutable shader state while the game is still loading. No
    // drawable/texture working set or per-frame observer is retained by this.
    static dispatch_once_t warmPipeline;
    if((texture.usage&MTLTextureUsageShaderRead)&&!rhgGameLayer.framebufferOnly){
        dispatch_once(&warmPipeline,^{id<MTLDevice> device=texture.device;MTLPixelFormat format=texture.pixelFormat;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{@autoreleasepool{(void)rhgCachedOverlayPipeline(device,format);}});
        });
    }
    uint32_t textureFlags=0;
    if(texture.usage&MTLTextureUsageShaderRead)textureFlags|=RHG_REMOTE_TEXTURE_SHADER_READABLE;
    if(rhgGameLayer.framebufferOnly)textureFlags|=RHG_REMOTE_TEXTURE_FRAMEBUFFER_ONLY;
    RHGRequest first={.surfaceID=rhgRemoteContext.contextId,.width=(uint32_t)texture.width,.height=(uint32_t)texture.height,.pixelFormat=(uint32_t)texture.pixelFormat,.deviceRegistryID=texture.device.registryID,.remoteTextureFlags=textureFlags};
    if(count<RHG_REMOTE_TRACE_LIMIT)rhgRemoteWriteGeometry(rhgRemoteGeometry(count));
    [drawable addPresentedHandler:^(id<MTLDrawable>native){
        // A zero timestamp denotes a dropped/warmup frame and must not uncover
        // Ready. A virtual or remote display never gives a time, though: there
        // a row of drawn frames is the only sign that the game can be seen.
        double presented=native.presentedTime;
        atomic_fetch_add(&rhgRemoteCallbacks,1);
        if(ReadyMetricsGetMode() != READY_METRICS_MODE_DISABLED && isfinite(presented) && presented > 0){
            ReadyMetricsRecordPresented(presented, 0);
        }
        BOOL timed=isfinite(presented)&&presented>0;
        if((timed||atomic_fetch_add(&rhgRemoteUntimed,1)+1>=RHG_REMOTE_UNTIMED_FRAMES)&&!atomic_exchange(&rhgRemoteFirstSent,true)){
            rhgRemoteRestoreObservers();
            dispatch_async(rhgGPUCompletionWorker(),^{@autoreleasepool{RHGReply accepted=rhgExchange(RHG_REMOTE_FIRST_FRAME,first);if(accepted.surfaceID!=first.surfaceID)rhgFail(@"remote-layer-context-ack-mismatch");}});
        }
    }];
    // Bound startup observation even if presentation callbacks run later.
    if(count==RHG_REMOTE_STARTUP_LIMIT-1)rhgRemoteRestoreObservers();
}
static id rhgRemoteNextDrawable(CAMetalLayer *layer,SEL selector){
    rhgRemoteAttach(layer);
    id<CAMetalDrawable>drawable=((id(*)(id,SEL))rhgRemoteOriginalNext)(layer,selector);
    rhgRemoteObserveDrawable(drawable);
    return drawable;
}
static id rhgRemoteUpdateDrawable(CAMetalDisplayLinkUpdate *update,SEL selector){
    if(rhgGameLayer)rhgRemoteAttach(rhgGameLayer);
    id<CAMetalDrawable>drawable=((id(*)(id,SEL))rhgRemoteOriginalUpdate)(update,selector);
    if(!rhgGameLayer)rhgFail(@"remote-layer-display-link-not-attached");
    rhgRemoteObserveDrawable(drawable);
    return drawable;
}
typedef id(*RHGRemoteInit)(id __attribute__((ns_consumed)),SEL,CAMetalLayer*) __attribute__((ns_returns_retained));
static id rhgRemoteDisplayLinkInit(id self __attribute__((ns_consumed)),SEL selector,CAMetalLayer *layer){
    rhgRemoteAttach(layer);
    id link=((RHGRemoteInit)rhgRemoteOriginalInit)(self,selector,layer);
    rhgRemoteRestore(class_getInstanceMethod(CAMetalDisplayLink.class,@selector(initWithMetalLayer:)),(IMP)rhgRemoteDisplayLinkInit,rhgRemoteOriginalInit);
    return link;
}
static void rhgInstallRemoteLayer(void){
    rhgRemoteLock=[NSRecursiveLock new];
    Method next=class_getInstanceMethod(CAMetalLayer.class,@selector(nextDrawable));
    Method update=class_getInstanceMethod(CAMetalDisplayLinkUpdate.class,@selector(drawable));
    Method init=class_getInstanceMethod(CAMetalDisplayLink.class,@selector(initWithMetalLayer:));
    if(!next||!update||!init)rhgFail(@"remote-layer-native-observer-api-unavailable");
    rhgRemoteOriginalNext=method_setImplementation(next,(IMP)rhgRemoteNextDrawable);
    rhgRemoteOriginalUpdate=method_setImplementation(update,(IMP)rhgRemoteUpdateDrawable);
    rhgRemoteOriginalInit=method_setImplementation(init,(IMP)rhgRemoteDisplayLinkInit);
}
#if defined(__arm64__)
// Metal exposes no reader for MTLFunctionConstantValues. Mirror only its
// public scalar inputs in the admitted Ready renderer session. Keep the
// native object valid for all normal framework users in the same process.
typedef MTLFunctionConstantValues *(*RHGCopyConstants)(id,SEL,NSZone *) __attribute__((ns_returns_retained));
static IMP rhgConstantIndex, rhgConstantRange, rhgConstantName, rhgConstantReset, rhgConstantCopy;
static void rhgSetConstantIndex(MTLFunctionConstantValues *values,SEL selector,const void *bytes,MTLDataType type,NSUInteger index){
    @synchronized(values){
        ((void(*)(id,SEL,const void *,MTLDataType,NSUInteger))rhgConstantIndex)(values,selector,bytes,type,index);
        RNMRecordConstants(values,bytes,type,NSMakeRange(index,1));
    }
}
static void rhgSetConstantRange(MTLFunctionConstantValues *values,SEL selector,const void *bytes,MTLDataType type,NSRange range){
    @synchronized(values){
        ((void(*)(id,SEL,const void *,MTLDataType,NSRange))rhgConstantRange)(values,selector,bytes,type,range);
        RNMRecordConstants(values,bytes,type,range);
    }
}
static void rhgSetConstantName(MTLFunctionConstantValues *values,SEL selector,const void *bytes,MTLDataType type,NSString *name){
    @synchronized(values){
        ((void(*)(id,SEL,const void *,MTLDataType,id))rhgConstantName)(values,selector,bytes,type,name);
        RNMRejectNamedConstants(values);
    }
}
static void rhgResetConstantValues(MTLFunctionConstantValues *values,SEL selector){
    @synchronized(values){
        ((void(*)(id,SEL))rhgConstantReset)(values,selector);
        RNMResetConstants(values);
    }
}
static MTLFunctionConstantValues *rhgCopyConstantValues(MTLFunctionConstantValues *,SEL,NSZone *) __attribute__((ns_returns_retained));
static MTLFunctionConstantValues *rhgCopyConstantValues(MTLFunctionConstantValues *values,SEL selector,NSZone *zone){
    @synchronized(values){
        MTLFunctionConstantValues *copy=((RHGCopyConstants)rhgConstantCopy)(values,selector,zone);
        RNMCopyConstants(values,copy);
        return copy;
    }
}
static void rhgInstallFunctionConstants(void){
    // MTLFunctionConstantValues is a class cluster. An instance returned by
    // the public initializer can override all five public methods. Observe
    // those implementations only, and keep the original object fully usable.
    MTLFunctionConstantValues *probe=[MTLFunctionConstantValues new];
    Class type=object_getClass(probe);
    if(!type || ![probe isKindOfClass:MTLFunctionConstantValues.class])
        rhgFail(@"metal-function-constants-unavailable");
    rhgConstantIndex=class_getMethodImplementation(type,@selector(setConstantValue:type:atIndex:));
    rhgConstantRange=class_getMethodImplementation(type,@selector(setConstantValues:type:withRange:));
    rhgConstantName=class_getMethodImplementation(type,@selector(setConstantValue:type:withName:));
    rhgConstantReset=class_getMethodImplementation(type,@selector(reset));
    rhgConstantCopy=class_getMethodImplementation(type,@selector(copyWithZone:));
    rhgHook(type,@selector(setConstantValue:type:atIndex:),(IMP)rhgSetConstantIndex);
    rhgHook(type,@selector(setConstantValues:type:withRange:),(IMP)rhgSetConstantRange);
    rhgHook(type,@selector(setConstantValue:type:withName:),(IMP)rhgSetConstantName);
    rhgHook(type,@selector(reset),(IMP)rhgResetConstantValues);
    rhgHook(type,@selector(copyWithZone:),(IMP)rhgCopyConstantValues);
}
#endif
static void rhgInstallMetal(void) {
    rhgPrepareHookStorage();
#if defined(__arm64__)
    if(rhgExternalMetal){
        rhgInstallFunctionConstants();
        rhgHook(CAMetalLayer.class,@selector(setDevice:),(IMP)rhgSetLayerRenderer);
        rhgHook(CAMetalLayer.class,@selector(device),(IMP)rhgLayerRenderer);
    }
#endif
    if(rhgRemoteLayerMode())rhgInstallRemoteLayer();else rhgReplace(CAMetalLayer.class,@selector(nextDrawable),(IMP)rhgNextDrawable);
    rhgHook(object_getClass(NSEvent.class),@selector(mouseLocation),(IMP)rhgMouseLocation);
    rhgHook(NSEvent.class,@selector(deltaX),(IMP)rhgEventDelta);rhgHook(NSEvent.class,@selector(deltaY),(IMP)rhgEventDelta);
    rhgHook(NSEvent.class,@selector(scrollingDeltaX),(IMP)rhgEventDelta);rhgHook(NSEvent.class,@selector(scrollingDeltaY),(IMP)rhgEventDelta);
    rhgHook(NSEvent.class,@selector(locationInWindow),(IMP)rhgEventLocation);rhgHook(NSEvent.class,@selector(window),(IMP)rhgEventWindow);
    rhgHook(NSEvent.class,@selector(windowNumber),(IMP)rhgEventWindowNumber);
    rhgHook(NSRunningApplication.class,@selector(isActive),(IMP)rhgRunningApplicationActive);
    rhgHook(NSRunningApplication.class,@selector(activateWithOptions:),(IMP)rhgRunningApplicationActivate);
    rhgHook(NSRunningApplication.class,@selector(activateFromApplication:options:),(IMP)rhgRunningApplicationActivateFrom);
    rhgHook(NSRunningApplication.class,@selector(unhide),(IMP)rhgRunningApplicationUnhide);
    rhgHook(NSView.class,@selector(gestureRecognizers),(IMP)rhgGetGestures);
    rhgHook(NSView.class,@selector(setGestureRecognizers:),(IMP)rhgSetGestures);
    rhgHook(NSView.class,@selector(addGestureRecognizer:),(IMP)rhgAddGesture);
    rhgHook(NSView.class,@selector(removeGestureRecognizer:),(IMP)rhgRemoveGesture);
    rhgHook(NSGestureRecognizer.class,@selector(view),(IMP)rhgGestureView);
    rhgHook(NSView.class,@selector(addCursorRect:cursor:),(IMP)rhgAddCursorRect);
    rhgHook(NSView.class,@selector(removeCursorRect:cursor:),(IMP)rhgRemoveCursorRect);
    rhgHook(NSView.class,@selector(discardCursorRects),(IMP)rhgDiscardCursorRects);
    Class cursor=object_getClass(NSCursor.class);rhgHook(cursor,@selector(hide),(IMP)rhgCursorHide);rhgHook(cursor,@selector(unhide),(IMP)rhgCursorUnhide);
    rhgHook(cursor,@selector(setHiddenUntilMouseMoves:),(IMP)rhgCursorUntilMove);rhgHook(cursor,NSSelectorFromString(@"isHidden"),(IMP)rhgCursorHidden);
}
#if defined(__arm64__)
// What Ready told this process is for this process: a program the game starts would
// otherwise load Ready's libraries too, without the session they need, and knock at
// a door that is not its own. Everything below was read by now. Only what the Steam
// adapters were told stays: inserted beside this library, one of them asks for its
// name when the game first turns to Steam.
static BOOL rhgOwnEntry(const char *entry){
    static const char *const ours[]={"READY_","RHG_","METAL2VULKAN_","MESA_SHADER_CACHE_DISABLE=","DYLD_INSERT_LIBRARIES="};
    if(!strncmp(entry,"READY_STEAM_",12))return NO;
    for(size_t i=0;i<sizeof ours/sizeof *ours;i++)if(!strncmp(entry,ours[i],strlen(ours[i])))return YES;
    return NO;
}
static void rhgConsumeEnvironment(char **original){
    (void)rhgPointerTraceEnabled();(void)rhgTextureCacheEnabled();(void)rhgRemoteTraceEnabled();(void)rhgRemoteLayerMode();
    (void)RNPNow();
    char ***list=_NSGetEnviron();
    for(size_t i=0;*list&&(*list)[i];){
        const char *entry=(*list)[i],*end=strchr(entry,'=');
        char name[256];const size_t length=end?(size_t)(end-entry):0;
        if(!length||length>=sizeof name||!rhgOwnEntry(entry)){i++;continue;}
        memcpy(name,entry,length);name[length]=0;
        // The next entry takes this one's place.
        if(unsetenv(name))i++;
    }
    // A setenv since the start has moved the list. main() still gets the first one,
    // and may hand it on.
    if(original&&original!=*list){
        char **kept=original;
        for(char **entry=original;*entry;entry++)if(!rhgOwnEntry(*entry))*kept++=*entry;
        *kept=NULL;
    }
}
#endif
__attribute__((constructor))static void rhgInstall(int argc,char **argv,char **environment) {@autoreleasepool{
    (void)argc;(void)argv;(void)environment;
    ReadyMetricsInit();
    const char *service=getenv("READY_HOSTED_GAME_SERVICE"),*nonce=getenv("READY_HOSTED_GAME_NONCE");
    if(!service||!nonce)rhgFail(@"explicit-host-capability-required");
    const char *apple=getenv("READY_NATIVE_APPLE_METAL");
    if(apple){
        if(strcmp(apple,"1"))rhgFail(@"invalid-apple-metal-choice");
        rhgSelectAppleMetal();
    }
    const char *registry=getenv("READY_NATIVE_METAL_REGISTRY_ID");
    if(registry)rhgSelectRemovableMetal(registry);
#if defined(__arm64__)
    // The renderer starts here, not at the game's first Metal call. dyld runs the
    // constructors of injected libraries before anything of the game: its +load
    // methods, its static constructors and those of the libraries it brings, all of
    // which may ask for a device, enumerate devices or touch a CAMetalLayer. They
    // must find ours, and the environment that names it must be gone by then. dyld
    // holds no lock while it runs them, so the threads started from here can load
    // libraries and resolve symbols, and this one can wait for them. (Inside a
    // dlopen it would be different: this library is never loaded that way.) No
    // thread of Rust or of the driver exists before this call, and the game has none
    // of its own yet. The page tracker wants just that.
    const BOOL local=RNMLocalSelected();
    if(rhgWantsExternalMetal()){
        if(rhgRemoteLayerMode())rhgFail(@"native-metal-needs-direct-host");
        rhgConnect(); // Require RHG_HELLO and validated host metadata first.
        // Never the other route instead: the launch ends with this message.
        if(!RNMConnect())rhgFail(local?@"native-metal-local-start-failed":@"native-metal-connection-failed");
        rhgExternalMetal=YES;
        (void)RNMHostedDevice();
    }
#endif
    rhgTracePrepareOutput();rhgRemoteTraceConstructor();
    rhgInstallSessionScratch();rhgInstallMetal();rhgInstallWindows();
#if defined(__arm64__)
    if(local)rhgConsumeEnvironment(environment);
#endif
}}
