/* SPDX-License-Identifier: GPL-3.0-only */
/* AppKit objects remain real and game-owned. Only their visibility, input and
 * existing CA contexts are hosted. No framebuffer copy or game/SDK patching. */
#import <Cocoa/Cocoa.h>
#import <Carbon/Carbon.h>
#import <ApplicationServices/ApplicationServices.h>
#import <QuartzCore/QuartzCore.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl3.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <servers/bootstrap.h>
#import <stdatomic.h>
#import <pthread.h>
#import <unistd.h>
#import <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#import "RHGWineProtocol.h"
#import "ReadyCursorImage.h"
#import "RHGWineWindows.h"
#import "RHGScrollEvent.h"
#include "ReadyOpenGLBackdrop.inc"
#include "ReadyMetrics.inc"

@interface RNWWindow:NSObject
@property(nonatomic,weak)NSWindow *window;
@property(nonatomic,strong)id context;
@property(nonatomic)uint64_t identity,generation,owner,candidateOwner;
@property(nonatomic)BOOL visible,closed,registered,presented,renderer,focused;
@property(atomic)BOOL rendererReady,firstGLQueued;
@property(nonatomic)NSPoint pointer;
@property(nonatomic)uint32_t buttons,queuedButtons;
@property(nonatomic)uint64_t modifiers;
@property(nonatomic)BOOL associated,pendingWarp,fullScreen;
@property(nonatomic,strong)NSCursor*cursorSent;
@property(atomic,strong)NSData*cursorPixels;
@property(atomic)BOOL cursorDrawn;
@property(atomic)double cursorX,cursorY,cursorCanvasWidth,cursorCanvasHeight;
@property(nonatomic)uint32_t cursorHideCount,cursorHideSynced;
@property(nonatomic)CGPoint pendingGlobal;
@property(nonatomic)NSRect savedFrame;
@property(nonatomic,weak)NSView *fullscreenView;
@property(nonatomic)NSRect savedRendererFrame;
@property(nonatomic)NSAutoresizingMaskOptions savedRendererAutoresizing;
@property(nonatomic,strong)NSMapTable<NSView*,NSNumber*> *webUpdates;
@property(nonatomic)unsigned diagnostics;
@property(nonatomic)double firstDiagnostic,lastDiagnostic,createdAt,visibleAt,presentedAt;
@property(nonatomic,weak)NSButton *pressedButton;
@property(nonatomic,strong)NSMutableSet<NSNumber*> *pressedKeys;
@property(nonatomic,strong)NSMutableDictionary<NSNumber*,NSData*> *keys,*flags;
@property(nonatomic)RHGWineRequest prior;
@property(nonatomic,copy)NSString *priorTitle;
@property(nonatomic,weak)NSView *rendererView;
@property(nonatomic)uint32_t drawableWidth,drawableHeight,traceWidth,traceHeight;
@property(nonatomic)BOOL highResolution,resolutionPolicyKnown,backingOverride,glBlurSupported,blurRequested,blurAnimated,blurPrepared,blurReady,blurUnavailable,blurFence,glTracePending;
@property(nonatomic)uint64_t blurEpoch;
@property(nonatomic)RHGOverlayTransition blurTransition,blurPreviousTransition;
@property(nonatomic)unsigned glGeometryRows;
@end
@implementation RNWWindow @end
@interface RNWWeakView:NSObject
@property(nonatomic,weak)NSView *view;
@end
@implementation RNWWeakView @end
@interface RNWWeakBackdrop:NSObject
@property(nonatomic,weak)RNWGLBackdrop *value;
@end
@implementation RNWWeakBackdrop @end
@interface RNWRendererView:NSOpenGLView @end
@implementation RNWRendererView
-(NSView*)hitTest:(NSPoint)point{(void)point;return nil;}
@end
@interface RNWModal:NSObject
@property(nonatomic,strong)RNWWindow *record,*parent;
@property(nonatomic)BOOL finished;
@property(nonatomic)NSModalResponse response;
@end
@implementation RNWModal @end
@interface RNWMenuContent:NSView @end
@implementation RNWMenuContent
-(BOOL)isFlipped{return YES;}
@end
@interface RNWMenuPanel:NSPanel @end
@implementation RNWMenuPanel @end
@interface RNWMenu:NSObject
@property(nonatomic,strong)NSMenu *menu;
@property(nonatomic,strong)NSArray<NSMenuItem*> *items;
@property(nonatomic,strong)RNWMenuPanel *panel;
@property(nonatomic,strong)NSMutableDictionary<NSNumber*,NSButton*> *rows;
@property(nonatomic,weak)NSPopUpButton *popup;
@property(nonatomic,weak)RNWWindow *parent;
@property(nonatomic)BOOL finished;
@property(nonatomic)NSInteger selected,highlighted;
-(void)choose:(NSButton*)sender;
-(void)key:(NSEvent*)event;
@end
static NSMutableArray<RNWMenu*> *rnwMenus;
static NSInteger rnwPresentMenu(NSMenu*,NSView*,NSPoint,NSPopUpButton*);
static NSMutableArray<RNWModal*> *rnwModals;
static IMP rnwModalWindowOriginal,rnwStopModalOriginal,rnwStopModalCodeOriginal,rnwAbortModalOriginal;

static NSMapTable<NSWindow*,RNWWindow*> *rnwWindows;
static NSMutableDictionary<NSNumber*,RNWWindow*> *rnwByID;
static __weak RNWWindow *rnwSelected;
static mach_port_t rnwPeer,rnwReceive;
static uint8_t rnwNonce[RHG_NONCE_BYTES];
static pthread_mutex_t rnwRPC=PTHREAD_MUTEX_INITIALIZER,rnwGLMutex=PTHREAD_MUTEX_INITIALIZER;
static RHGReply rnwMetadata;
static uint64_t rnwSequence,rnwIdentity;
static _Atomic bool rnwStopped,rnwNeedGL;
static _Atomic bool rnwFocus=true,rnwInputHeld,rnwRestoringPointer;static _Thread_local BOOL rnwInternal;
static _Atomic bool rnwEnabled;
static _Atomic bool rnwBackdropWork,rnwGeometryWork;
#ifdef READY_NATIVE_GL_FIXTURE
static _Atomic uint64_t rnwGeometryQueries,rnwGeometryDispatches;
uint64_t ReadyNativeGLGeometryQueries(void){return atomic_load(&rnwGeometryQueries);}
uint64_t ReadyNativeGLGeometryDispatches(void){return atomic_load(&rnwGeometryDispatches);}
#endif
static BOOL rnwLiveOverlayRegistered,rnwCursorImages;
static NSCursor*rnwCurrentCursor;
static _Atomic uint32_t rnwCursorHideCount;
static _Atomic bool rnwCursorWork,rnwCursorUntilMoved;
static BOOL rnwCursorProfile;
static _Atomic bool rnwCursorDrawEnabled=true;
static _Atomic uint64_t rnwProfileFrames,rnwProfileCursorCalls,rnwProfileCursorNs;
static _Atomic uintptr_t rnwProfileContext;
static double rnwProfileLast;
static void rnwRequestLauncherReturn(void);
static BOOL rnwLauncherReturnSent;
static void rnwCursorProfileTick(void){
 if(!rnwCursorProfile)return;double now=CACurrentMediaTime();if(!rnwProfileLast){rnwProfileLast=now;return;}if(now-rnwProfileLast<1)return;
 const char*temporary=getenv("TMPDIR");char path[PATH_MAX];BOOL enabled=YES;
 if(temporary&&temporary[0]=='/'&&snprintf(path,sizeof path,"%s/ready-cursor-control-%ld",temporary,(long)getpid())<(int)sizeof path){
  int fd=open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);if(fd>=0){struct stat st;char command=0;if(!fstat(fd,&st)&&S_ISREG(st.st_mode)&&st.st_uid==getuid()&&!(st.st_mode&077)&&st.st_nlink==1&&st.st_size>=1&&st.st_size<=2&&read(fd,&command,1)==1&&(command=='0'||command=='1'||command=='P')){enabled=command!='0';if(command=='P'&&!rnwLauncherReturnSent)rnwRequestLauncherReturn();}close(fd);}
 }
 atomic_store(&rnwCursorDrawEnabled,enabled);uint64_t frames=atomic_exchange(&rnwProfileFrames,0),calls=atomic_exchange(&rnwProfileCursorCalls,0),ns=atomic_exchange(&rnwProfileCursorNs,0);
 fprintf(stderr,"{\"type\":\"game-cursor-profile\",\"seconds\":%.4f,\"frames\":%llu,\"fps\":%.3f,\"cursorCalls\":%llu,\"cursorCPUMsPerCall\":%.4f,\"drawEnabled\":%s,\"foreground\":%s}\n",now-rnwProfileLast,(unsigned long long)frames,frames/(now-rnwProfileLast),(unsigned long long)calls,calls?(ns/1e6/calls):0,enabled?"true":"false",rnwFocus&&!rnwInputHeld?"true":"false");rnwProfileLast=now;
}
static IMP rnwCursorSetOriginal,rnwCursorPushOriginal,rnwCursorPopOriginal,rnwCursorClassPopOriginal;
static pthread_mutex_t rnwPointerMutex=PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint32_t rnwGlobalButtons;static _Atomic uint64_t rnwGlobalModifiers,rnwKeyBits[4];static double rnwPrimaryTop;
static CGPoint rnwVirtualQuartz;static BOOL rnwHavePointer,rnwDefaultAssociation=YES;
static id<NSObject> rnwActivity;
static NSMutableArray<NSEvent*> *rnwEvents;
static NSMutableDictionary<NSNumber*,NSDictionary*> *rnwEventData;static NSMutableArray<NSNumber*> *rnwEventOrder;static uint64_t rnwEventSequence;
static char rnwEventKey,rnwGLWindowKey,rnwGLViewKey,rnwRendererViewKey,rnwGLBackdropKey,rnwResolutionPolicyKey;
static IMP rnwResolutionPolicyOriginal;
static NSMutableDictionary<NSValue*,RNWWindow*> *rnwGLRecords;
static NSMutableDictionary<NSValue*,RNWWeakBackdrop*> *rnwGLBackdrops;
static NSMapTable<NSOpenGLContext*,NSView*> *rnwPendingGL;
static void rnwRegisterGL(NSOpenGLContext*,NSView*);
static void rnwSetGLView(NSOpenGLContext*,SEL,NSView*);
static void rnwApplyPointerPolicy(RNWWindow*);
static void rnwSyncCursorHide(RNWWindow*);
static void rnwPublishCursor(RNWWindow*);
static double rnwDX,rnwDY;
static void rnwPublish(RNWWindow *record);
static void rnwBindOrdering(Class type);
static void rnwClosed(RNWWindow *record);
static void rnwDeliver(RNWWindow *record,RHGInput input);
static void rnwGLOverlayInput(RNWWindow*,RHGInput);
static void rnwRefreshBackdropWorkLocked(void);
static void rnwNotifyApplicationFocus(void);
static void rnwFail(const char *reason){fprintf(stderr,"{\"type\":\"native-window-session\",\"failure\":\"%s\"}\n",reason);_exit(78);}
static void rnwMain(void(^body)(void)){
 if(NSThread.isMainThread){body();return;}
 CFRunLoopPerformBlock(CFRunLoopGetMain(),kCFRunLoopCommonModes,body);CFRunLoopWakeUp(CFRunLoopGetMain());
}
static BOOL rnwExchange(void *bytes,size_t length,uint32_t op,RHGReply *out){
 if(atomic_load(&rnwStopped))return NO;
 pthread_mutex_lock(&rnwRPC);
 RHGRequest prefix={0};uint32_t reserved;memcpy(&reserved,(char*)bytes+offsetof(RHGRequest,reserved),4);
 prefix.h=(mach_msg_header_t){.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE),.msgh_size=(mach_msg_size_t)length,.msgh_remote_port=rnwPeer,.msgh_local_port=rnwReceive};
 prefix.magic=RHG_MAGIC;prefix.version=RHG_VERSION;prefix.op=op;prefix.reserved=reserved;prefix.requestID=++rnwSequence;memcpy(prefix.nonce,rnwNonce,sizeof rnwNonce);memcpy(bytes,&prefix,offsetof(RHGRequest,frameID));
 kern_return_t error=mach_msg(bytes,MACH_SEND_MSG|MACH_SEND_TIMEOUT,(mach_msg_size_t)length,0,MACH_PORT_NULL,3000,MACH_PORT_NULL);
 RHGReplyReceive incoming={0};if(!error)error=mach_msg(&incoming.message.h,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,sizeof incoming,rnwReceive,3000,MACH_PORT_NULL);
 RHGReply *reply=&incoming.message;
 BOOL valid=!error&&!(reply->h.msgh_bits&MACH_MSGH_BITS_COMPLEX)&&reply->h.msgh_size==sizeof(*reply)&&reply->magic==RHG_MAGIC&&reply->version==RHG_VERSION&&reply->op==op&&reply->requestID==prefix.requestID&&reply->eventCount<=RHG_MAX_EVENTS;
 if(valid&&reply->status==RHG_OK){rnwMetadata=*reply;if(out)*out=*reply;}
 pthread_mutex_unlock(&rnwRPC);
 if(valid&&reply->status==RHG_REJECTED&&op>=RHG_WINE_BLUR_PREPARED&&op<=RHG_WINE_BLUR_UNAVAILABLE)return NO;
 if(!valid||reply->status!=RHG_OK)rnwFail("host-transport-rejected");return YES;
}
static void rnwSend(RHGWineRequest request,RHGReply *reply){request.sessionVersion=RHG_WINE_SESSION_VERSION;rnwExchange(&request,sizeof request,request.op,reply);}
static RNWWindow *rnwRecord(NSWindow *window,BOOL create){
 if(!window)return nil;RNWWindow *record=[rnwWindows objectForKey:window];
 if(!record&&create){
  if(rnwByID.count>=RHG_WINE_MAX_WINDOWS||rnwIdentity==UINT64_MAX)rnwFail("window-limit");
  record=[RNWWindow new];record.window=window;record.createdAt=NSProcessInfo.processInfo.systemUptime;record.pressedKeys=[NSMutableSet new];record.keys=[NSMutableDictionary new];record.flags=[NSMutableDictionary new];record.identity=++rnwIdentity;record.generation=1;record.candidateOwner=rnwSelected.identity;
  record.associated=YES;record.cursorX=record.cursorY=.5;record.pointer=NSMakePoint(window.contentView.bounds.size.width/2,window.contentView.bounds.size.height/2);[rnwWindows setObject:record forKey:window];rnwByID[@(record.identity)]=record;
 }
 return record;
}
static BOOL rnwUI(NSView *view,unsigned depth){
 if(!view||depth>24)return NO;
 if([view isKindOfClass:NSControl.class]||[view isKindOfClass:NSText.class]||[view isKindOfClass:NSProgressIndicator.class])return YES;
 NSString *name=NSStringFromClass(view.class);if([name containsString:@"WebView"]||[name containsString:@"Alert"]||[name containsString:@"Menu"])return YES;
 for(NSView *child in view.subviews)if(rnwUI(child,depth+1))return YES;return NO;
}
static id rnwContext(CALayer *layer){SEL selector=NSSelectorFromString(@"context");return [layer respondsToSelector:selector]?((id(*)(id,SEL))objc_msgSend)(layer,selector):nil;}
static uint32_t rnwContextID(id context){SEL selector=NSSelectorFromString(@"contextId");return [context respondsToSelector:selector]?((uint32_t(*)(id,SEL))objc_msgSend)(context,selector):0;}
static void rnwRestoreWebUpdates(RNWWindow *record){
 SEL setter=NSSelectorFromString(@"setShouldUpdateWhileOffscreen:");
 for(NSView *view in record.webUpdates.keyEnumerator.allObjects)if([view respondsToSelector:setter])((void(*)(id,SEL,BOOL))objc_msgSend)(view,setter,[[record.webUpdates objectForKey:view]boolValue]);
 [record.webUpdates removeAllObjects];
}
static void rnwPrepareWebViews(RNWWindow *record,NSView *view,unsigned depth){
 if(!view||depth>32)return;Class web=NSClassFromString(@"WebView");SEL getter=NSSelectorFromString(@"shouldUpdateWhileOffscreen"),setter=NSSelectorFromString(@"setShouldUpdateWhileOffscreen:");
 if(web&&[view isKindOfClass:web]&&[view respondsToSelector:getter]&&[view respondsToSelector:setter]){
  if(!record.webUpdates)record.webUpdates=[NSMapTable weakToStrongObjectsMapTable];
  if(![record.webUpdates objectForKey:view])[record.webUpdates setObject:@(((BOOL(*)(id,SEL))objc_msgSend)(view,getter))forKey:view];
  if(!((BOOL(*)(id,SEL))objc_msgSend)(view,getter))((void(*)(id,SEL,BOOL))objc_msgSend)(view,setter,YES);
 }
 for(NSView *child in view.subviews)rnwPrepareWebViews(record,child,depth+1);
}
static void rnwRefreshUI(RNWWindow *record,BOOL first){
 if(!record||record.closed||!record.window)return;
 if(record.renderer||!record.visible){rnwRestoreWebUpdates(record);return;}
 for(NSView *web in record.webUpdates.keyEnumerator.allObjects)if(web.window!=record.window){SEL setter=NSSelectorFromString(@"setShouldUpdateWhileOffscreen:");if([web respondsToSelector:setter])((void(*)(id,SEL,BOOL))objc_msgSend)(web,setter,[[record.webUpdates objectForKey:web]boolValue]);[record.webUpdates removeObjectForKey:web];}
 NSView *view=record.window.contentView;rnwPrepareWebViews(record,view,0);[view layoutSubtreeIfNeeded];
 // The source window is never physically ordered in. Its dirty native views
 // still need a display pass, including after a nested AppKit/HTML action.
 if(first)[view setNeedsDisplay:YES];[view displayIfNeeded];
}
static void rnwViewFacts(NSView *view,NSMutableArray *facts,unsigned depth){
 if(!view||depth>12||facts.count>=128)return;
 [facts addObject:@{@"class":NSStringFromClass(view.class)?:@"",@"depth":@(depth),@"hidden":@(view.hidden),@"bounds":@[@(view.bounds.origin.x),@(view.bounds.origin.y),@(view.bounds.size.width),@(view.bounds.size.height)],@"layer":view.layer?NSStringFromClass(view.layer.class):@"",@"opacity":view.layer?@(view.layer.opacity):@1}];
 for(NSView *child in view.subviews)rnwViewFacts(child,facts,depth+1);
}
static void rnwUIFacts(RNWWindow *record){
 const char *trace=getenv("READY_NATIVE_WINDOW_TRACE");if(!trace||strcmp(trace,"1")||record.renderer||!record.visible||record.diagnostics>=41)return;
 double now=NSProcessInfo.processInfo.systemUptime;if(record.diagnostics&&(now-record.firstDiagnostic>10||now-record.lastDiagnostic<.25))return;
 record.diagnostics++;record.lastDiagnostic=now;if(record.diagnostics==1)record.firstDiagnostic=now;
 NSMutableArray *web=[NSMutableArray new];
 for(NSView *view in record.webUpdates.keyEnumerator.allObjects){
  SEL evaluate=NSSelectorFromString(@"stringByEvaluatingJavaScriptFromString:");if(![view respondsToSelector:evaluate])continue;
  // Technical rendering state only: never URLs, text, forms, cookies or account
  // data. This bounded opt-in read is not on the game's rendering path.
  NSString *script=@"(function(){var b=document.body,w=innerWidth,h=innerHeight,a=document.elementsFromPoint?document.elementsFromPoint(w/2,h/2).slice(0,3):[],p=window.performance,t=p&&p.timing,n=t&&t.navigationStart;function ms(x){return n&&x>=n?x-n:null}return JSON.stringify({ready:document.readyState,visibility:document.visibilityState,children:b?b.children.length:0,width:b?b.offsetWidth:0,height:b?b.offsetHeight:0,performance:{ageMilliseconds:p&&p.now?p.now():null,domInteractiveMilliseconds:t?ms(t.domInteractive):null,domContentLoadedMilliseconds:t?ms(t.domContentLoadedEventEnd):null,loadMilliseconds:t?ms(t.loadEventEnd):null},center:a.map(function(e){var s=getComputedStyle(e);return {tag:e.tagName,opacity:s.opacity,display:s.display,visibility:s.visibility,background:s.backgroundColor}}),media:Array.prototype.map.call(document.querySelectorAll('video'),function(v){return {ready:v.readyState,paused:v.paused,time:v.currentTime,ended:v.ended}})})})()";
  NSString *json=((id(*)(id,SEL,id))objc_msgSend)(view,evaluate,script);NSData *data=[json dataUsingEncoding:NSUTF8StringEncoding];id facts=data?[NSJSONSerialization JSONObjectWithData:data options:0 error:NULL]:nil;
  if(facts)[web addObject:facts];
 }
 NSMutableArray *views=[NSMutableArray new];rnwViewFacts(record.window.contentView,views,0);
 NSDictionary *facts=@{@"type":@"native-window-ui-state",@"window":@(record.identity),@"sample":@(record.diagnostics),@"windowAgeMilliseconds":@((now-record.createdAt)*1000),@"visibleAgeMilliseconds":record.visibleAt?@((now-record.visibleAt)*1000):NSNull.null,@"presentationAgeMilliseconds":record.presentedAt?@((now-record.presentedAt)*1000):NSNull.null,@"queryMilliseconds":@((NSProcessInfo.processInfo.systemUptime-now)*1000),@"windowClass":NSStringFromClass(record.window.class)?:@"",@"contentClass":NSStringFromClass(record.window.contentView.class)?:@"",@"activationPolicy":@(NSApp.activationPolicy),@"logicalFocus":@(atomic_load(&rnwFocus)),@"web":web,@"views":views};
 NSData *encoded=[NSJSONSerialization dataWithJSONObject:facts options:NSJSONWritingSortedKeys error:NULL];if(encoded)fprintf(stderr,"%.*s\n",(int)encoded.length,(const char*)encoded.bytes);
}
static void rnwPublish(RNWWindow *record){
 if(!NSThread.isMainThread||!record||record.closed||!record.window)return;
 NSWindow *window=record.window;NSView *view=window.contentView;
 if(!view)return;
 // Associate contexts set before the view was attached to its window.
 for(NSOpenGLContext *context in rnwPendingGL.keyEnumerator.allObjects){NSView *requested=[rnwPendingGL objectForKey:context];if(requested.window==window)rnwRegisterGL(context,requested);}
 if(record.renderer&&!record.rendererReady)return;
 if(record.renderer&&record.rendererView){NSView*render=record.rendererView;BOOL high=render.wantsBestResolutionOpenGLSurface;NSSize size=high?[render convertRectToBacking:render.bounds].size:render.bounds.size;GLint enabled=0,override[2]={0};NSOpenGLContext*glContext=[render isKindOfClass:NSOpenGLView.class]?[(NSOpenGLView*)render openGLContext]:nil;BOOL explicitBacking=glContext&&CGLIsEnabled(glContext.CGLContextObj,kCGLCESurfaceBackingSize,&enabled)==kCGLNoError&&enabled&&CGLGetParameter(glContext.CGLContextObj,kCGLCPSurfaceBackingSize,override)==kCGLNoError&&override[0]>0&&override[1]>0&&override[0]<=8192&&override[1]<=8192&&(uint64_t)override[0]*override[1]<=33554432;if(explicitBacking)size=NSMakeSize(override[0],override[1]);
  pthread_mutex_lock(&rnwGLMutex);record.highResolution=high;record.backingOverride=explicitBacking;record.drawableWidth=(uint32_t)ceil(fmax(0,size.width));record.drawableHeight=(uint32_t)ceil(fmax(0,size.height));if(getenv("READY_NATIVE_WINDOW_TRACE")&&record.glGeometryRows<16&&(record.traceWidth!=record.drawableWidth||record.traceHeight!=record.drawableHeight)){record.glTracePending=YES;atomic_store(&rnwGeometryWork,true);}pthread_mutex_unlock(&rnwGLMutex);}
 if(!record.renderer&&!record.registered&&!rnwUI(view,0)&&![window isKindOfClass:NSPanel.class]&&NSApp.modalWindow!=window&&!window.sheetParent)return;
 view.wantsLayer=YES;rnwRefreshUI(record,!record.registered);if(!record.registered){[window displayIfNeeded];[CATransaction flush];}
 id context=rnwContext(view.layer);uint32_t cid=rnwContextID(context);if(!cid)return;record.context=context;
 NSRect frame=window.frame,content=[window contentRectForFrameRect:frame];
 RNWWindow *parent=rnwRecord(window.sheetParent?:window.parentWindow,NO);
 BOOL modal=window.sheetParent!=nil||NSApp.modalWindow==window;
 if(!parent&&modal&&rnwSelected!=record)parent=rnwSelected;
 if(parent&&parent!=record)record.owner=parent.identity;if(modal&&!record.owner)record.owner=record.candidateOwner;
 NSString *type=NSStringFromClass(window.class);BOOL tool=[type containsString:@"Menu"]||[type containsString:@"Popover"]||[type containsString:@"Tooltip"];
 if(tool&&!record.owner)record.owner=record.candidateOwner?:rnwSelected.identity;
 uint32_t flags=(record.visible?RHG_WINE_VISIBLE:0)|(modal?RHG_WINE_MODAL:0)|(tool?RHG_WINE_TOOL:0)|((window.styleMask&NSWindowStyleMaskResizable)?RHG_WINE_RESIZABLE:0);
 for(RNWWindow *other in rnwByID.allValues)if(other.visible&&!other.closed&&other.window.sheetParent==window)flags|=RHG_WINE_DISABLED;
 if(NSApp.modalWindow&&NSApp.modalWindow!=window)flags|=RHG_WINE_DISABLED;
 double scale=window.backingScaleFactor,top=NSMaxY(NSScreen.screens.firstObject.frame);rnwPrimaryTop=top;
 RHGWineRequest q={.op=RHG_WINE_WINDOW_UPDATE,.windowID=record.identity,.generation=record.generation,.ownerID=record.owner,.kind=record.renderer?RHG_WINDOW_OPENGL:RHG_WINE_BITMAP,.contextID=cid,.flags=flags,
  .x=content.origin.x,.y=top-NSMaxY(content),.logicalWidth=content.size.width,.logicalHeight=content.size.height,.sourceWidth=frame.size.width,.sourceHeight=frame.size.height,
  .contentX=fmax(0,content.origin.x-frame.origin.x),.contentY=fmax(0,frame.size.height-(content.origin.y-frame.origin.y+content.size.height)),.width=(uint32_t)ceil(frame.size.width*scale),.height=(uint32_t)ceil(frame.size.height*scale)};
 if(q.logicalWidth<1||q.logicalHeight<1||q.width>8192||q.height>8192)return;
 RHGWineRequest previous=record.prior;BOOL needsPresent=!record.presented||previous.kind!=q.kind||previous.contextID!=q.contextID;
 if(!record.registered||memcmp(&q,&previous,sizeof q)){rnwSend(q,NULL);pthread_mutex_lock(&rnwPointerMutex);record.prior=q;record.cursorCanvasWidth=q.logicalWidth;record.cursorCanvasHeight=q.logicalHeight;pthread_mutex_unlock(&rnwPointerMutex);record.registered=YES;}
 NSString *title=window.title?:@"";
 if(![record.priorTitle isEqual:title]){
  RHGWineTitleRequest t={.sessionVersion=RHG_WINE_SESSION_VERSION,.windowID=record.identity,.generation=record.generation};NSUInteger used=0;
  [title getBytes:t.title maxLength:sizeof(t.title)-1 usedLength:&used encoding:NSUTF8StringEncoding options:0 range:NSMakeRange(0,title.length) remainingRange:NULL];t.title[used]=0;
  rnwExchange(&t,sizeof t,RHG_WINE_WINDOW_TITLE,NULL);record.priorTitle=title;
 }
 if(needsPresent){rnwApplyPointerPolicy(record);rnwSend((RHGWineRequest){.op=RHG_WINE_WINDOW_PRESENTED,.windowID=record.identity,.generation=record.generation,.contextID=cid},NULL);record.presented=YES;if(!record.presentedAt)record.presentedAt=NSProcessInfo.processInfo.systemUptime;}
 rnwUIFacts(record);
}
static void rnwFocusWindow(RNWWindow*,BOOL);
static void rnwClosed(RNWWindow *record){
 if(!record||record.closed)return;rnwRestoreWebUpdates(record);record.closed=YES;
 if(record.registered)rnwSend((RHGWineRequest){.op=RHG_WINE_WINDOW_CLOSED,.windowID=record.identity,.generation=record.generation},NULL);
 pthread_mutex_lock(&rnwGLMutex);record.blurRequested=NO;record.blurAnimated=NO;for(NSValue *key in rnwGLRecords.allKeys)if(rnwGLRecords[key]==record){[rnwGLRecords removeObjectForKey:key];[rnwGLBackdrops removeObjectForKey:key];}rnwRefreshBackdropWorkLocked();pthread_mutex_unlock(&rnwGLMutex);
 if(rnwSelected==record){RNWWindow *next=rnwByID[@(record.owner)];if(!next)for(RNWWindow*r in rnwByID.allValues)if(r!=record&&r.visible&&!r.closed){next=r;break;}rnwSelected=next;rnwFocusWindow(next,rnwFocus);}
 if(record.window)[rnwWindows removeObjectForKey:record.window];[rnwByID removeObjectForKey:@(record.identity)];record.context=nil;
}
static void rnwFocusWindow(RNWWindow *record,BOOL focused){
 if(!record||record.closed)return;BOOL previous=record.focused;record.focused=focused;
 if(focused)rnwSelected=record;
 if(previous!=focused){
  // Calling the original becomeKeyWindow can activate an accessory process.
  // Keep focus local to this session and deliver its native notifications.
  [NSNotificationCenter.defaultCenter postNotificationName:focused?NSWindowDidBecomeKeyNotification:NSWindowDidResignKeyNotification object:record.window];
  record.window.contentView.needsDisplay=YES;
 }
}
static id rnwModalWindow(NSApplication *app,SEL s){return rnwModals.lastObject.record.window?:((id(*)(id,SEL))rnwModalWindowOriginal)(app,s);}
static NSModalResponse rnwRunModal(NSApplication *app,SEL s,NSWindow *window){
 (void)app;(void)s;RNWModal *session=[RNWModal new];session.parent=rnwSelected;session.record=rnwRecord(window,YES);session.response=NSModalResponseAbort;
 if(session.parent!=session.record)session.record.owner=session.parent.identity;
 [rnwModals addObject:session];session.record.visible=YES;rnwFocusWindow(session.record,rnwFocus);
 for(RNWWindow *record in rnwByID.allValues)rnwPublish(record);
 while(!session.finished&&!session.record.closed&&!atomic_load(&rnwStopped)){
  @autoreleasepool{CFRunLoopRunInMode((CFStringRef)NSModalPanelRunLoopMode,.008,true);}
 }
 session.record.visible=NO;rnwFocusWindow(session.record,NO);[rnwModals removeLastObject];rnwSelected=session.parent;rnwFocusWindow(session.parent,rnwFocus);
 for(RNWWindow *record in rnwByID.allValues)rnwPublish(record);
 return session.response;
}
static void rnwStopModal(NSApplication *app,SEL s){RNWModal *session=rnwModals.lastObject;if(session){session.response=NSModalResponseStop;session.finished=YES;}else((void(*)(id,SEL))rnwStopModalOriginal)(app,s);}
static void rnwStopModalCode(NSApplication *app,SEL s,NSModalResponse code){RNWModal *session=rnwModals.lastObject;if(session){session.response=code;session.finished=YES;}else((void(*)(id,SEL,NSModalResponse))rnwStopModalCodeOriginal)(app,s,code);}
static void rnwAbortModal(NSApplication *app,SEL s){RNWModal *session=rnwModals.lastObject;if(session){session.response=NSModalResponseAbort;session.finished=YES;}else((void(*)(id,SEL))rnwAbortModalOriginal)(app,s);}
static NSModalResponse rnwAlertModal(NSAlert *alert,SEL s){(void)s;[alert layout];return rnwRunModal(NSApp,@selector(runModalForWindow:),alert.window);}
static void rnwApplyPointerPolicy(RNWWindow *record){
 rnwPublishCursor(record);
 if(!record.registered)return;
 rnwSend((RHGWineRequest){.op=RHG_WINE_POINTER,.windowID=record.identity,.generation=record.generation,.kind=RHG_POINTER_ASSOCIATE,.flags=record.associated},NULL);
 if(record.pendingWarp){RHGWineRequest q=record.prior;double x=fmax(0,fmin(1,(record.pendingGlobal.x-q.x)/fmax(1,q.logicalWidth))),y=fmax(0,fmin(1,(record.pendingGlobal.y-q.y)/fmax(1,q.logicalHeight)));record.pointer=NSMakePoint(x*q.logicalWidth,(1-y)*q.logicalHeight);rnwSend((RHGWineRequest){.op=RHG_WINE_POINTER,.windowID=record.identity,.generation=record.generation,.kind=RHG_POINTER_WARP,.x=record.pointer.x/fmax(1,q.logicalWidth),.y=1-record.pointer.y/fmax(1,q.logicalHeight)},NULL);record.pendingWarp=NO;}
 rnwSyncCursorHide(record);
}
static void rnwPublishCursor(RNWWindow*r){
 if(!rnwCursorImages||!r.registered||!rnwCurrentCursor||r.cursorSent==rnwCurrentCursor)return;
 NSMutableData*data=RHGEncodeCursor(rnwCurrentCursor,r.identity,r.generation);if(!data)return;
 if(rnwExchange(data.mutableBytes,data.length,RHG_WINE_CURSOR_IMAGE,NULL)){r.cursorSent=rnwCurrentCursor;r.cursorPixels=data;atomic_store(&rnwCursorWork,true);}
}
static void rnwCursorSet(NSCursor*cursor,SEL selector){
 if(!atomic_load(&rnwEnabled)){((void(*)(id,SEL))rnwCursorSetOriginal)(cursor,selector);return;}
 // Keep AppKit's process-local currentCursor/push/pop bookkeeping intact.
 // Association and hide/show remain the separately virtualized APIs.
 ((void(*)(id,SEL))rnwCursorSetOriginal)(cursor,selector);
 rnwMain(^{rnwCurrentCursor=cursor;rnwPublishCursor(rnwSelected);});
}
static void rnwCursorAfterStack(void){if(atomic_load(&rnwEnabled))rnwMain(^{NSCursor*cursor=NSCursor.currentCursor;if(cursor){rnwCurrentCursor=cursor;rnwPublishCursor(rnwSelected);}});}
static void rnwCursorPush(id cursor,SEL selector){((void(*)(id,SEL))rnwCursorPushOriginal)(cursor,selector);rnwCursorAfterStack();}
static void rnwCursorPop(id cursor,SEL selector){((void(*)(id,SEL))rnwCursorPopOriginal)(cursor,selector);rnwCursorAfterStack();}
static void rnwCursorClassPop(id cursor,SEL selector){((void(*)(id,SEL))rnwCursorClassPopOriginal)(cursor,selector);rnwCursorAfterStack();}
static CGError rnwAssociate(boolean_t associated){
 if(!atomic_load(&rnwEnabled))return CGAssociateMouseAndMouseCursorPosition(associated);RNWWindow*r=rnwSelected;rnwDefaultAssociation=associated!=0;if(!r)return kCGErrorSuccess;r.associated=associated!=0;
 if(r.registered)rnwSend((RHGWineRequest){.op=RHG_WINE_POINTER,.windowID=r.identity,.generation=r.generation,.kind=RHG_POINTER_ASSOCIATE,.flags=associated!=0},NULL);return kCGErrorSuccess;
}
static CGError rnwWarp(CGPoint point){
 if(!atomic_load(&rnwEnabled))return CGWarpMouseCursorPosition(point);if(!isfinite(point.x)||!isfinite(point.y))return kCGErrorIllegalArgument;if(rnwRestoringPointer)return kCGErrorSuccess;
 RNWWindow*r=rnwSelected;pthread_mutex_lock(&rnwPointerMutex);RHGWineRequest q=r.prior;rnwVirtualQuartz=point;rnwHavePointer=YES;pthread_mutex_unlock(&rnwPointerMutex);
 if(r){r.pendingGlobal=point;r.pendingWarp=YES;}
 if(r&&q.logicalWidth>0){double x=fmax(0,fmin(1,(point.x-q.x)/q.logicalWidth)),y=fmax(0,fmin(1,(point.y-q.y)/q.logicalHeight));r.pointer=NSMakePoint(x*q.logicalWidth,(1-y)*q.logicalHeight);r.cursorX=x;r.cursorY=y;if(r.registered){rnwSend((RHGWineRequest){.op=RHG_WINE_POINTER,.windowID=r.identity,.generation=r.generation,.kind=RHG_POINTER_WARP,.x=x,.y=y},NULL);r.pendingWarp=NO;}}return kCGErrorSuccess;
}
static CGError rnwMove(CGDirectDisplayID display,CGPoint point){if(!atomic_load(&rnwEnabled))return CGDisplayMoveCursorToPoint(display,point);CGRect rect=CGDisplayBounds(display);if(CGRectIsEmpty(rect))return kCGErrorIllegalArgument;return rnwWarp(CGPointMake(rect.origin.x+point.x,rect.origin.y+point.y));}
static void rnwSyncCursorHide(RNWWindow*r){
 if(!r)return;r.cursorHideCount=rnwCursorHideCount;if(!r.registered)return;
 while(r.cursorHideSynced<r.cursorHideCount){rnwSend((RHGWineRequest){.op=RHG_WINE_POINTER,.windowID=r.identity,.generation=r.generation,.kind=RHG_POINTER_CURSOR,.flags=RHG_CURSOR_HIDE},NULL);r.cursorHideSynced++;}
 while(r.cursorHideSynced>r.cursorHideCount){rnwSend((RHGWineRequest){.op=RHG_WINE_POINTER,.windowID=r.identity,.generation=r.generation,.kind=RHG_POINTER_CURSOR,.flags=RHG_CURSOR_SHOW},NULL);r.cursorHideSynced--;}
}
static CGError rnwHide(CGDirectDisplayID display){if(!atomic_load(&rnwEnabled))return CGDisplayHideCursor(display);if(rnwCursorHideCount>=1024)return kCGErrorIllegalArgument;rnwCursorHideCount++;rnwSyncCursorHide(rnwSelected);return kCGErrorSuccess;}
static CGError rnwShow(CGDirectDisplayID display){if(!atomic_load(&rnwEnabled))return CGDisplayShowCursor(display);if(rnwCursorHideCount)rnwCursorHideCount--;rnwSyncCursorHide(rnwSelected);return kCGErrorSuccess;}
static void rnwLastDelta(int32_t*x,int32_t*y){if(!atomic_load(&rnwEnabled)){CGGetLastMouseDelta(x,y);return;}pthread_mutex_lock(&rnwGLMutex);if(x)*x=rnwFocus&&!rnwInputHeld?(int32_t)lrint(rnwDX):0;if(y)*y=rnwFocus&&!rnwInputHeld?(int32_t)lrint(rnwDY):0;rnwDX=rnwDY=0;pthread_mutex_unlock(&rnwGLMutex);}
static CGEventRef rnwCreateEvent(CGEventSourceRef source) CF_RETURNS_RETAINED;
static CGEventRef rnwCreateEvent(CGEventSourceRef source){CGEventRef event=CGEventCreate(source);if(event&&atomic_load(&rnwEnabled)&&!source){pthread_mutex_lock(&rnwPointerMutex);if(rnwHavePointer)CGEventSetLocation(event,rnwVirtualQuartz);pthread_mutex_unlock(&rnwPointerMutex);CGEventSetFlags(event,(CGEventFlags)(rnwInputHeld?0:rnwGlobalModifiers));}return event;}
#define RNW_INTERPOSE(replacement,original) __attribute__((used))static const struct{const void *new_fn,*old_fn;}rnw_##original __attribute__((section("__DATA,__interpose")))={(const void*)replacement,(const void*)original}
static BOOL rnwLaunchSelected(void){const char *value=getenv("READY_NATIVE_WINDOW_SESSION");return value&&!strcmp(value,"1");}
static _Thread_local BOOL rnwBundleQuery;
static BOOL rnwMainBundle(CFBundleRef bundle){if(rnwBundleQuery)return NO;rnwBundleQuery=YES;BOOL main=bundle&&bundle==CFBundleGetMainBundle();rnwBundleQuery=NO;return main;}
static CFTypeRef rnwBundleValue(CFBundleRef bundle,CFStringRef key){
 // Cocoa can cache launch policy while initializing the application, before
 // sharedApplication returns. Override only activation hints, in memory and
 // only for this process's main bundle. Its identity/version/files stay intact.
 if(rnwLaunchSelected()&&key&&rnwMainBundle(bundle)){
  if(CFEqual(key,CFSTR("LSBackgroundOnly")))return kCFBooleanTrue;
  if(CFEqual(key,CFSTR("LSUIElement")))return kCFBooleanFalse;
 }
 return CFBundleGetValueForInfoDictionaryKey(bundle,key);
}
static pthread_mutex_t rnwBundleMutex=PTHREAD_MUTEX_INITIALIZER;static CFMutableDictionaryRef rnwBundleInfo;
static CFDictionaryRef rnwBundleDictionary(CFBundleRef bundle){
 CFDictionaryRef original=CFBundleGetInfoDictionary(bundle);if(!rnwLaunchSelected()||!original||!rnwMainBundle(bundle))return original;
 pthread_mutex_lock(&rnwBundleMutex);
 if(!rnwBundleInfo){rnwBundleInfo=CFDictionaryCreateMutableCopy(kCFAllocatorDefault,0,original);if(rnwBundleInfo){CFDictionarySetValue(rnwBundleInfo,CFSTR("LSBackgroundOnly"),kCFBooleanTrue);CFDictionarySetValue(rnwBundleInfo,CFSTR("LSUIElement"),kCFBooleanFalse);}}
 CFDictionaryRef result=rnwBundleInfo?:original;pthread_mutex_unlock(&rnwBundleMutex);return result;
}
RNW_INTERPOSE(rnwBundleValue,CFBundleGetValueForInfoDictionaryKey);RNW_INTERPOSE(rnwBundleDictionary,CFBundleGetInfoDictionary);
static BOOL rnwOwnProcess(const ProcessSerialNumber *serial){
 if(!serial)return NO;if(serial->highLongOfPSN==0&&serial->lowLongOfPSN==kCurrentProcess)return YES;
 ProcessSerialNumber current={0};if(GetCurrentProcess(&current)==noErr&&current.highLongOfPSN==serial->highLongOfPSN&&current.lowLongOfPSN==serial->lowLongOfPSN)return YES;
 pid_t pid=0;return GetProcessPID(serial,&pid)==noErr&&pid==getpid();
}
static void rnwEarlyBackground(void){
 // Run before Cocoa initializes the app's foreground-declared bundle. Waiting
 // until sharedApplication returns can already allow a launch activation.
 ProcessSerialNumber serial={0};if(GetCurrentProcess(&serial)==noErr)(void)TransformProcessType(&serial,kProcessTransformToBackgroundApplication);
}
static OSErr rnwFrontProcess(const ProcessSerialNumber *serial){
 if(!atomic_load(&rnwEnabled)||!rnwOwnProcess(serial))return SetFrontProcess(serial);rnwMain(^{rnwNotifyApplicationFocus();});return noErr;
}
static OSStatus rnwFrontProcessOptions(const ProcessSerialNumber *serial,OptionBits options){
 if(!atomic_load(&rnwEnabled)||!rnwOwnProcess(serial))return SetFrontProcessWithOptions(serial,options);rnwMain(^{rnwNotifyApplicationFocus();});return noErr;
}
static OSErr rnwGetFrontProcess(ProcessSerialNumber *serial){
 if(!atomic_load(&rnwEnabled)||!atomic_load(&rnwFocus))return GetFrontProcess(serial);return serial?GetCurrentProcess(serial):paramErr;
}
static OSStatus rnwTransformProcess(const ProcessSerialNumber *serial,ProcessApplicationTransformState state){
 BOOL own=atomic_load(&rnwEnabled)&&rnwOwnProcess(serial);OSStatus result=own&&NSApp.activationPolicy==NSApplicationActivationPolicyProhibited?noErr:TransformProcessType(serial,own?kProcessTransformToBackgroundApplication:state);
 if(getenv("READY_NATIVE_WINDOW_TRACE"))fprintf(stderr,"{\"type\":\"native-process-transform\",\"self\":%s,\"requested\":%u,\"status\":%d}\n",own?"true":"false",(unsigned)state,(int)result);return result;
}
static _Atomic uint64_t rnwSystemUI;
static OSStatus rnwSetSystemUI(SystemUIMode mode,SystemUIOptions options){
 if(!atomic_load(&rnwEnabled))return SetSystemUIMode(mode,options);atomic_store(&rnwSystemUI,((uint64_t)options<<32)|(uint32_t)mode);return noErr;
}
static void rnwGetSystemUI(SystemUIMode *mode,SystemUIOptions *options){
 if(!atomic_load(&rnwEnabled)){GetSystemUIMode(mode,options);return;}uint64_t value=atomic_load(&rnwSystemUI);if(mode)*mode=(SystemUIMode)(uint32_t)value;if(options)*options=(SystemUIOptions)(value>>32);
}
RNW_INTERPOSE(rnwFrontProcess,SetFrontProcess);RNW_INTERPOSE(rnwFrontProcessOptions,SetFrontProcessWithOptions);RNW_INTERPOSE(rnwGetFrontProcess,GetFrontProcess);RNW_INTERPOSE(rnwTransformProcess,TransformProcessType);RNW_INTERPOSE(rnwSetSystemUI,SetSystemUIMode);RNW_INTERPOSE(rnwGetSystemUI,GetSystemUIMode);
RNW_INTERPOSE(rnwAssociate,CGAssociateMouseAndMouseCursorPosition);RNW_INTERPOSE(rnwWarp,CGWarpMouseCursorPosition);RNW_INTERPOSE(rnwMove,CGDisplayMoveCursorToPoint);RNW_INTERPOSE(rnwHide,CGDisplayHideCursor);RNW_INTERPOSE(rnwShow,CGDisplayShowCursor);RNW_INTERPOSE(rnwLastDelta,CGGetLastMouseDelta);RNW_INTERPOSE(rnwCreateEvent,CGEventCreate);
static void rnwCursorHide(id type,SEL s){(void)type;(void)s;rnwHide(CGMainDisplayID());}
static void rnwCursorShow(id type,SEL s){(void)type;(void)s;rnwShow(CGMainDisplayID());}
static void rnwCursorUntilMove(id type,SEL s,BOOL value){(void)type;(void)s;atomic_store(&rnwCursorUntilMoved,value);RNWWindow*r=rnwSelected;if(r.registered)rnwSend((RHGWineRequest){.op=RHG_WINE_POINTER,.windowID=r.identity,.generation=r.generation,.kind=RHG_POINTER_CURSOR,.flags=value?RHG_CURSOR_HIDE_UNTIL_MOVE:RHG_CURSOR_CANCEL_UNTIL_MOVE},NULL);}
@implementation RNWMenu
-(void)choose:(NSButton*)sender{NSInteger index=sender.tag;if(index<0||index>=(NSInteger)self.items.count)return;NSMenuItem *item=self.items[index];if(!item.enabled||item.separatorItem||item.hidden)return;if(item.submenu){rnwPresentMenu(item.submenu,sender,NSMakePoint(NSMaxX(sender.bounds),NSMaxY(sender.bounds)),nil);self.selected=-1;}else self.selected=index;self.finished=YES;}
-(void)key:(NSEvent*)event{
 if(event.keyCode==53){self.finished=YES;self.selected=-1;return;}
 if(event.keyCode==36||event.keyCode==76){NSButton *row=self.rows[@(self.highlighted)];if(row)[self choose:row];return;}
 if(event.keyCode==125||event.keyCode==126){NSInteger step=event.keyCode==125?1:-1;for(NSInteger i=self.highlighted+step;i>=0&&i<(NSInteger)self.items.count;i+=step)if(self.rows[@(i)].enabled){[self.rows[@(self.highlighted)]highlight:NO];self.highlighted=i;[self.rows[@(i)]highlight:YES];break;}}
}
@end
static NSInteger rnwPresentMenu(NSMenu *menu,NSView *view,NSPoint point,NSPopUpButton *popup){
 if(!menu)return -1;if(!view&&rnwSelected.window){NSWindow *window=rnwSelected.window;view=window.contentView;point=[view convertPoint:[window convertPointFromScreen:point]fromView:nil];}if(!view.window)return -1;
 id<NSMenuDelegate>delegate=menu.delegate;if([delegate respondsToSelector:@selector(menuWillOpen:)])[delegate menuWillOpen:menu];[menu update];
 RNWMenu *session=[RNWMenu new];session.menu=menu;session.items=[menu.itemArray copy];session.popup=popup;session.parent=rnwRecord(view.window,YES);session.rows=[NSMutableDictionary new];session.selected=-1;session.highlighted=popup?popup.indexOfSelectedItem:0;
 CGFloat width=fmax(160,popup?popup.bounds.size.width:180),height=8;
 for(NSMenuItem*item in session.items)if(!item.hidden){height+=item.separatorItem?8:24;width=fmax(width,[item.title sizeWithAttributes:@{NSFontAttributeName:[NSFont menuFontOfSize:0]}].width+56);}
 CGFloat documentHeight=height;height=fmin(640,height);width=fmin(640,width);NSPoint anchor=[view.window convertPointToScreen:[view convertPoint:point toView:nil]];
 session.panel=[[RNWMenuPanel alloc]initWithContentRect:NSMakeRect(anchor.x,anchor.y-height,width,height)styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];session.panel.releasedWhenClosed=NO;session.panel.backgroundColor=NSColor.windowBackgroundColor;session.panel.contentView.wantsLayer=YES;session.panel.contentView.layer.cornerRadius=6;session.panel.contentView.layer.masksToBounds=YES;
 NSScrollView *scroll=[[NSScrollView alloc]initWithFrame:session.panel.contentView.bounds];scroll.autoresizingMask=NSViewWidthSizable|NSViewHeightSizable;scroll.hasVerticalScroller=documentHeight>height;scroll.autohidesScrollers=YES;scroll.drawsBackground=NO;RNWMenuContent *document=[[RNWMenuContent alloc]initWithFrame:NSMakeRect(0,0,width,documentHeight)];scroll.documentView=document;[session.panel.contentView addSubview:scroll];
 CGFloat y=4;for(NSUInteger i=0;i<session.items.count;i++){NSMenuItem *item=session.items[i];if(item.hidden)continue;if(item.separatorItem){NSBox*separator=[[NSBox alloc]initWithFrame:NSMakeRect(8,y+3,width-16,1)];separator.boxType=NSBoxSeparator;[document addSubview:separator];y+=8;continue;}
  NSButton *row=[NSButton buttonWithTitle:[NSString stringWithFormat:@"%@%@%@",item.state==NSControlStateValueOn?@"✓  ":@"   ",item.title,item.submenu?@"  ›":@""]target:session action:@selector(choose:)];row.frame=NSMakeRect(4,y,width-8,24);row.tag=(NSInteger)i;row.bordered=NO;row.alignment=NSTextAlignmentLeft;row.font=[NSFont menuFontOfSize:0];row.enabled=item.enabled;[document addSubview:row];session.rows[@(i)]=row;y+=24;
 }
 RNWWindow *record=rnwRecord(session.panel,YES);record.owner=session.parent.identity;[rnwMenus addObject:session];[session.panel orderFront:nil];rnwPublish(record);
 while(!session.finished&&!record.closed&&!session.parent.closed&&session.parent.visible&&!atomic_load(&rnwStopped)){@autoreleasepool{CFRunLoopRunInMode((CFStringRef)NSModalPanelRunLoopMode,.008,true);}}
 [session.panel close];[rnwMenus removeLastObject];if([delegate respondsToSelector:@selector(menuDidClose:)])[delegate menuDidClose:menu];
 if(session.selected>=0){NSMenuItem *item=session.items[session.selected];NSInteger actual=[menu indexOfItem:item];if(actual>=0&&item.enabled){if(popup){[popup selectItemAtIndex:actual];[popup sendAction:popup.action to:popup.target];}else [menu performActionForItemAtIndex:actual];return actual;}}
 return -1;
}
static BOOL rnwMenuPopup(NSMenu *menu,SEL s,NSMenuItem*item,NSPoint point,NSView*view){(void)s;(void)item;return rnwPresentMenu(menu,view,point,nil)>=0;}
static void rnwContextMenu(id type,SEL s,NSMenu *menu,NSEvent *event,NSView *view){(void)type;(void)s;rnwPresentMenu(menu,view,[view convertPoint:event.locationInWindow fromView:nil],nil);}
static IMP rnwMenuCancelOriginal;
static void rnwMenuCancel(NSMenu *menu,SEL s){for(RNWMenu *session in rnwMenus.reverseObjectEnumerator)if(session.menu==menu){session.finished=YES;session.selected=-1;return;}((void(*)(id,SEL))rnwMenuCancelOriginal)(menu,s);}
static IMP rnwOrderOriginal,rnwVisibleOriginal,rnwKeyOriginal,rnwMainOriginal,rnwMakeKeyOriginal,rnwToggleOriginal,rnwInitOriginal,rnwInitScreenOriginal,rnwSetViewOriginal,rnwGLViewOriginal;
static NSEvent *rnwCurrentEvent;static IMP rnwCurrentEventOriginal;
static IMP rnwMouseOriginal,rnwWindowMouseOriginal,rnwRunningActivateOriginal,rnwRunningActivateFromOriginal,rnwSendEventOriginal,rnwNextEventOriginal,rnwNextPrivateOriginal;
static void rnwOrder(NSWindow *window,SEL selector,NSWindowOrderingMode mode,NSInteger relative){
 (void)selector;(void)relative;
 RNWWindow *record=rnwRecord(window,YES);BOOL previous=record.visible;record.visible=mode!=NSWindowOut;
 if(previous!=record.visible){
  if(record.visible&&!record.visibleAt)record.visibleAt=NSProcessInfo.processInfo.systemUptime;
  NSString *name=record.visible?@"NSWindowWillOrderOnScreenNotification":@"NSWindowWillOrderOffScreenNotification";
  NSString *__unsafe_unretained const *exported=(NSString *__unsafe_unretained const*)dlsym(RTLD_DEFAULT,name.UTF8String);
  [NSNotificationCenter.defaultCenter postNotificationName:exported?*exported:name object:window];
  [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidChangeOcclusionStateNotification object:window];
 }
 if(record.visible&&!rnwSelected)rnwSelected=record;
 CFRunLoopPerformBlock(CFRunLoopGetMain(),kCFRunLoopCommonModes,^{for(RNWWindow *r in rnwByID.allValues)rnwPublish(r);});CFRunLoopWakeUp(CFRunLoopGetMain());
}
static BOOL rnwVisible(NSWindow *w,SEL s){RNWWindow *r=rnwRecord(w,NO);return r&&!r.closed?r.visible:((BOOL(*)(id,SEL))rnwVisibleOriginal)(w,s);}
static NSWindowOcclusionState rnwOcclusion(NSWindow*w,SEL s){(void)s;RNWWindow*r=rnwRecord(w,NO);return r&&r.visible?NSWindowOcclusionStateVisible:0;}
static BOOL rnwKey(NSWindow *w,SEL s){RNWWindow*r=rnwRecord(w,NO);return r&&!r.closed?r.visible&&r.focused&&rnwFocus:((BOOL(*)(id,SEL))rnwKeyOriginal)(w,s);}
static BOOL rnwMainWindow(NSWindow *w,SEL s){RNWWindow*r=rnwRecord(w,NO);return r&&!r.closed?r==rnwSelected&&r.visible:((BOOL(*)(id,SEL))rnwMainOriginal)(w,s);}
static void rnwMakeKey(NSWindow *w,SEL s){(void)s;RNWWindow*r=rnwRecord(w,YES);if(NSApp.modalWindow==w)r.visible=YES;rnwFocusWindow(r,YES);}
static void rnwResignKey(NSWindow*w,SEL s){(void)s;rnwFocusWindow(rnwRecord(w,NO),NO);}
static void rnwFront(NSWindow*w,SEL s,id sender){(void)sender;rnwOrder(w,@selector(orderWindow:relativeTo:),NSWindowAbove,0);if(s==@selector(makeKeyAndOrderFront:))rnwMakeKey(w,@selector(makeKeyWindow));}
static void rnwFrontRegardless(NSWindow*w,SEL s){(void)s;rnwOrder(w,@selector(orderWindow:relativeTo:),NSWindowAbove,0);}
static void rnwOut(NSWindow*w,SEL s,id sender){(void)s;(void)sender;rnwOrder(w,@selector(orderWindow:relativeTo:),NSWindowOut,0);}
static NSMutableSet<NSValue*> *rnwOrderedClasses;
static void rnwBindOrdering(Class type){
 if(!type||type==NSWindow.class)return;
 if(!rnwOrderedClasses)rnwOrderedClasses=[NSMutableSet new];NSValue *key=[NSValue valueWithPointer:(__bridge void*)type];if([rnwOrderedClasses containsObject:key])return;[rnwOrderedClasses addObject:key];
 unsigned count=0;Method *methods=class_copyMethodList(type,&count);
 for(unsigned i=0;i<count;i++){
  Method method=methods[i];SEL sel=method_getName(method);
  if(sel==@selector(orderWindow:relativeTo:)){IMP original=method_getImplementation(method);method_setImplementation(method,imp_implementationWithBlock(^(NSWindow*w,NSWindowOrderingMode mode,NSInteger relative){((void(*)(id,SEL,NSWindowOrderingMode,NSInteger))original)(w,sel,mode,relative);rnwOrder(w,sel,mode,relative);}));}
  else if(sel==@selector(makeKeyAndOrderFront:)||sel==@selector(orderFront:)){IMP original=method_getImplementation(method);method_setImplementation(method,imp_implementationWithBlock(^(NSWindow*w,id sender){((void(*)(id,SEL,id))original)(w,sel,sender);rnwFront(w,sel,sender);}));}
  else if(sel==@selector(orderOut:)){IMP original=method_getImplementation(method);method_setImplementation(method,imp_implementationWithBlock(^(NSWindow*w,id sender){((void(*)(id,SEL,id))original)(w,sel,sender);rnwOut(w,sel,sender);}));}
  else if(sel==@selector(orderFrontRegardless)){IMP original=method_getImplementation(method);method_setImplementation(method,imp_implementationWithBlock(^(NSWindow*w){((void(*)(id,SEL))original)(w,sel);rnwFrontRegardless(w,sel);}));}
 }free(methods);
}
static void rnwFullscreen(NSWindow *window,BOOL enter){RNWWindow *r=rnwRecord(window,YES);if(r.fullScreen==enter)return;r.fullScreen=enter;if(enter){r.savedFrame=window.frame;RHGReply meta={0};rnwSend((RHGWineRequest){.op=RHG_WINE_HELLO,.windowsPID=getpid(),.flags=RHG_WINE_CLIENT_SOURCE_GEOMETRY|RHG_WINE_CLIENT_INPUT_GATE|RHG_WINDOW_CLIENT_NATIVE_APPKIT|(rnwLiveOverlayRegistered?RHG_WINE_CLIENT_LIVE_OVERLAY:0)},&meta);double scale=fmax(1,meta.backingScale);double width=meta.logicalWidth>=1?meta.logicalWidth:meta.width/scale,height=meta.logicalHeight>=1?meta.logicalHeight:meta.height/scale;if(!isfinite(width)||!isfinite(height)||width<1||height<1||width>16384||height>16384)rnwFail("invalid-host-fullscreen-geometry");[window setContentSize:NSMakeSize(width,height)];}else{[window setFrame:r.savedFrame display:NO];if(r.fullscreenView){r.fullscreenView.autoresizingMask=r.savedRendererAutoresizing;r.fullscreenView.frame=r.savedRendererFrame;r.fullscreenView=nil;}}[window.contentView layoutSubtreeIfNeeded];if([r.rendererView isKindOfClass:NSOpenGLView.class])[(NSOpenGLView*)r.rendererView update];r.visible=YES;rnwPublish(r);}
static void rnwRendererFullscreen(NSView*view){RNWWindow*r=rnwRecord(view.window,YES);if(!r.fullscreenView){r.fullscreenView=view;r.savedRendererFrame=view.frame;r.savedRendererAutoresizing=view.autoresizingMask;}rnwFullscreen(view.window,YES);if(view!=view.window.contentView&&view.superview){view.frame=[view.superview convertRect:view.window.contentView.bounds fromView:view.window.contentView];view.autoresizingMask=NSViewWidthSizable|NSViewHeightSizable;}[view layoutSubtreeIfNeeded];if([r.rendererView isKindOfClass:NSOpenGLView.class])[(NSOpenGLView*)r.rendererView update];rnwPublish(r);}
static void rnwGLFullscreen(NSOpenGLContext *context,SEL selector){(void)selector;RNWWeakView *link=objc_getAssociatedObject(context,&rnwGLViewKey);NSView *view=link.view?:context.view?:rnwSelected.window.contentView;if(!view)rnwFail("unwindowed-opengl-fullscreen");rnwSetGLView(context,@selector(setView:),view);rnwRendererFullscreen(view);}
static void rnwToggle(NSWindow *w,SEL s,id sender){(void)s;(void)sender;rnwFullscreen(w,!rnwRecord(w,YES).fullScreen);}
static BOOL rnwViewFullscreen(NSView*v,SEL s,NSScreen*screen,NSDictionary*options){(void)s;(void)screen;(void)options;rnwRendererFullscreen(v);return YES;}
static void rnwViewExitFullscreen(NSView*v,SEL s,NSDictionary*options){(void)s;(void)options;rnwFullscreen(v.window,NO);}
static BOOL rnwViewIsFullscreen(NSView*v,SEL s){(void)s;return rnwRecord(v.window,NO).fullScreen;}
static IMP rnwPolicyOriginal,rnwRunningActiveOriginal,rnwSharedOriginal,rnwFinishLaunchingOriginal;
static _Thread_local BOOL rnwSettingPolicy;
static BOOL rnwDidFinishLaunching;static int rnwNotifiedFocus=-1;
static NSApplicationPresentationOptions rnwLogicalOptions;
static BOOL rnwPolicy(NSApplication*app,SEL s,NSApplicationActivationPolicy requested){
 (void)requested;if(app.activationPolicy==NSApplicationActivationPolicyProhibited)return YES;if(rnwSettingPolicy)return NO;
 rnwSettingPolicy=YES;((BOOL(*)(id,SEL,NSApplicationActivationPolicy))rnwPolicyOriginal)(app,s,NSApplicationActivationPolicyProhibited);rnwSettingPolicy=NO;return app.activationPolicy==NSApplicationActivationPolicyProhibited;
}
static void rnwDeferPolicy(void){static dispatch_once_t once;dispatch_once(&once,^{dispatch_async(dispatch_get_main_queue(),^{if(NSApp)rnwPolicy(NSApp,@selector(setActivationPolicy:),NSApplicationActivationPolicyProhibited);});});}
static id rnwShared(id type,SEL s){rnwEarlyBackground();id app=((id(*)(id,SEL))rnwSharedOriginal)(type,s);if(!rnwPolicy(app,@selector(setActivationPolicy:),NSApplicationActivationPolicyProhibited))rnwDeferPolicy();return app;}
static void rnwNotifyApplicationFocus(void){
 if(!rnwDidFinishLaunching||!NSApp)return;int focused=atomic_load(&rnwFocus)?1:0;if(rnwNotifiedFocus==focused)return;rnwNotifiedFocus=focused;
 [NSNotificationCenter.defaultCenter postNotificationName:focused?NSApplicationDidBecomeActiveNotification:NSApplicationDidResignActiveNotification object:NSApp];
}
static void rnwFinishLaunching(id app,SEL s){
 rnwPolicy(app,@selector(setActivationPolicy:),NSApplicationActivationPolicyProhibited);((void(*)(id,SEL))rnwFinishLaunchingOriginal)(app,s);rnwDidFinishLaunching=YES;
 if(!rnwPolicy(app,@selector(setActivationPolicy:),NSApplicationActivationPolicyProhibited))rnwDeferPolicy();rnwNotifyApplicationFocus();
}
static BOOL rnwRunningActive(NSRunningApplication *app,SEL s){return app.processIdentifier==getpid()?rnwFocus:((BOOL(*)(id,SEL))rnwRunningActiveOriginal)(app,s);}
static void rnwActivateSimple(id app,SEL s){(void)app;(void)s;}
static void rnwActivateSender(id app,SEL s,id sender){(void)app;(void)s;(void)sender;}
static void rnwSetPresentation(id app,SEL s,NSApplicationPresentationOptions options){(void)app;(void)s;rnwLogicalOptions=options;}
static NSApplicationPresentationOptions rnwGetPresentation(id app,SEL s){(void)app;(void)s;return rnwLogicalOptions;}
typedef id(*RNWInitIMP)(id __attribute__((ns_consumed)),SEL,NSRect,NSWindowStyleMask,NSBackingStoreType,BOOL) __attribute__((ns_returns_retained));
static id rnwInit(id w __attribute__((ns_consumed)),SEL s,NSRect frame,NSWindowStyleMask style,NSBackingStoreType backing,BOOL deferred) __attribute__((ns_returns_retained));
static id rnwInit(id w __attribute__((ns_consumed)),SEL s,NSRect frame,NSWindowStyleMask style,NSBackingStoreType backing,BOOL deferred){(void)deferred;id result=((RNWInitIMP)rnwInitOriginal)(w,s,frame,style,backing,NO);if(result)rnwBindOrdering(object_getClass(result));return result;}
typedef id(*RNWInitScreenIMP)(id __attribute__((ns_consumed)),SEL,NSRect,NSWindowStyleMask,NSBackingStoreType,BOOL,id) __attribute__((ns_returns_retained));
static id rnwInitScreen(id w __attribute__((ns_consumed)),SEL s,NSRect frame,NSWindowStyleMask style,NSBackingStoreType backing,BOOL deferred,NSScreen *screen) __attribute__((ns_returns_retained));
static id rnwInitScreen(id w __attribute__((ns_consumed)),SEL s,NSRect frame,NSWindowStyleMask style,NSBackingStoreType backing,BOOL deferred,NSScreen *screen){(void)deferred;id result=((RNWInitScreenIMP)rnwInitScreenOriginal)(w,s,frame,style,backing,NO,screen);if(result)rnwBindOrdering(object_getClass(result));return result;}
static id rnwAppKey(id app,SEL s){(void)app;(void)s;return rnwFocus?rnwSelected.window:nil;}
static BOOL rnwAppActive(id app,SEL s){(void)app;(void)s;return rnwFocus;}
static void rnwActivate(id app,SEL s,BOOL flag){(void)app;(void)s;(void)flag;}
static BOOL rnwRunningActivate(NSRunningApplication *app,SEL s,NSApplicationActivationOptions options){(void)s;(void)options;return app.processIdentifier==getpid()?YES:((BOOL(*)(id,SEL,NSApplicationActivationOptions))rnwRunningActivateOriginal)(app,s,options);}
static BOOL rnwRunningActivateFrom(NSRunningApplication *app,SEL s,NSRunningApplication *other,NSApplicationActivationOptions options){return app.processIdentifier==getpid()?YES:((BOOL(*)(id,SEL,id,NSApplicationActivationOptions))rnwRunningActivateFromOriginal)(app,s,other,options);}
static NSPoint rnwMouseLocation(id type,SEL s){pthread_mutex_lock(&rnwPointerMutex);BOOL valid=rnwHavePointer;CGPoint point=rnwVirtualQuartz;double top=rnwPrimaryTop;pthread_mutex_unlock(&rnwPointerMutex);return valid?NSMakePoint(point.x,top-point.y):((NSPoint(*)(id,SEL))rnwMouseOriginal)(type,s);}
static NSPoint rnwWindowMouse(NSWindow*w,SEL s){(void)s;RNWWindow *r=rnwRecord(w,NO);return r?[w convertPointFromScreen:rnwMouseLocation(NSEvent.class,@selector(mouseLocation))]:((NSPoint(*)(id,SEL))rnwWindowMouseOriginal)(w,s);}
static IMP rnwEventWindowOriginal,rnwEventLocationOriginal,rnwDeltaOriginalX,rnwDeltaOriginalY;
static _Thread_local BOOL rnwReadingEvent;
static NSDictionary *rnwPayload(NSEvent *event){
 if(!event)return nil;
 NSDictionary *payload=objc_getAssociatedObject(event,&rnwEventKey);if(payload)return payload;
 if(rnwReadingEvent)return nil;rnwReadingEvent=YES;CGEventRef cg=event.CGEvent;rnwReadingEvent=NO;if(cg){uint64_t token=(uint64_t)CGEventGetIntegerValueField(cg,kCGEventSourceUserData);if((token>>40)==0x524e57){payload=rnwEventData[@(token)];if(payload)objc_setAssociatedObject(event,&rnwEventKey,payload,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}}
 return payload;
}
static id rnwEventWindow(NSEvent*event,SEL s){NSDictionary*d=rnwPayload(event);return d?rnwByID[d[@"window"]].window:((id(*)(id,SEL))rnwEventWindowOriginal)(event,s);}
static NSPoint rnwEventLocation(NSEvent*event,SEL s){NSDictionary*d=rnwPayload(event);return d?[d[@"point"]pointValue]:((NSPoint(*)(id,SEL))rnwEventLocationOriginal)(event,s);}
static double rnwEventDelta(NSEvent*event,SEL s){NSDictionary*d=rnwPayload(event);BOOL x=s==@selector(deltaX);return d?[d[x?@"dx":@"dy"]doubleValue]:((double(*)(id,SEL))(x?rnwDeltaOriginalX:rnwDeltaOriginalY))(event,s);}
static void rnwApplyEventState(NSEvent *event){
 NSDictionary *d=rnwPayload(event);RNWWindow *r=d?rnwByID[d[@"window"]]:nil;if(!r||[d[@"generation"]unsignedLongLongValue]!=r.generation)return;
 unsigned kind=[d[@"kind"]unsignedIntValue],button=[d[@"button"]unsignedIntValue],key=[d[@"key"]unsignedIntValue];
 if(kind==RHG_MOUSE_DOWN&&button<32){r.buttons|=1u<<button;rnwGlobalButtons|=1u<<button;}if(kind==RHG_MOUSE_UP&&button<32){r.buttons&=~(1u<<button);rnwGlobalButtons&=~(1u<<button);}
 if(kind==RHG_KEY_DOWN)[r.pressedKeys addObject:@(key)];if(kind==RHG_KEY_UP)[r.pressedKeys removeObject:@(key)];r.modifiers=[d[@"modifiers"]unsignedLongLongValue];rnwGlobalModifiers=r.modifiers;if(key<256){uint64_t bit=UINT64_C(1)<<(key%64);if(kind==RHG_KEY_DOWN)atomic_fetch_or(&rnwKeyBits[key/64],bit);if(kind==RHG_KEY_UP)atomic_fetch_and(&rnwKeyBits[key/64],~bit);}
 if(kind==RHG_FLAGS&&key<256){uint64_t mask=0;unsigned first=key,second=key;switch(key){case 54:case 55:mask=NSEventModifierFlagCommand;first=54;second=55;break;case 56:case 60:mask=NSEventModifierFlagShift;first=56;second=60;break;case 58:case 61:mask=NSEventModifierFlagOption;first=58;second=61;break;case 59:case 62:mask=NSEventModifierFlagControl;first=59;second=62;break;case 57:mask=NSEventModifierFlagCapsLock;break;case 63:mask=NSEventModifierFlagFunction;break;default:break;}if(mask){if(r.modifiers&mask)atomic_fetch_or(&rnwKeyBits[key/64],UINT64_C(1)<<(key%64));else{atomic_fetch_and(&rnwKeyBits[first/64],~(UINT64_C(1)<<(first%64)));atomic_fetch_and(&rnwKeyBits[second/64],~(UINT64_C(1)<<(second%64)));}}}

}
static NSEvent *rnwTakeEvent(NSEventMask mask,BOOL dequeue){
 for(NSUInteger i=0;i<rnwEvents.count;i++){NSEvent *event=rnwEvents[i];if(mask&((NSEventMask)1<<event.type)){if(dequeue){[rnwEvents removeObjectAtIndex:i];rnwApplyEventState(event);}return event;}}return nil;
}
static NSEvent *rnwNextEvent(NSApplication *app,SEL selector,NSEventMask mask,NSDate*date,NSString*mode,BOOL dequeue){
 IMP native=selector==NSSelectorFromString(@"_nextEventMatchingEventMask:untilDate:inMode:dequeue:")?rnwNextPrivateOriginal:rnwNextEventOriginal;
 const char *queueTrace=getenv("READY_NATIVE_WINDOW_TRACE");static unsigned queueTraces=0;if(queueTrace&&rnwEvents.count&&queueTraces++<24)fprintf(stderr,"{\"type\":\"native-event-next\",\"queued\":%lu,\"mask\":%llu}\n",(unsigned long)rnwEvents.count,(unsigned long long)mask);
 NSEvent *queued=rnwTakeEvent(mask,dequeue);if(queued)return queued;
 NSDate *until=date;if([mode isEqualToString:NSEventTrackingRunLoopMode]||[mode isEqualToString:NSModalPanelRunLoopMode]||!(mask&NSEventMaskApplicationDefined)){NSDate *bounded=[NSDate dateWithTimeIntervalSinceNow:.008];if(!until||[until compare:bounded]==NSOrderedDescending)until=bounded;}
 for(unsigned i=0;i<16;i++){
  NSEvent *event=((id(*)(id,SEL,NSEventMask,id,id,BOOL))native)(app,selector,mask,until,mode,dequeue);
  queued=rnwTakeEvent(mask,dequeue);if(queued)return queued;
  if(event.type==NSEventTypeApplicationDefined&&event.subtype==0x524e){if(!dequeue)((id(*)(id,SEL,NSEventMask,id,id,BOOL))native)(app,selector,mask,[NSDate distantPast],mode,YES);continue;}
  if(event&&dequeue)rnwApplyEventState(event);return event;
 }return nil;
}
static NSUInteger rnwPressedButtons(id type,SEL s){(void)type;(void)s;return rnwFocus&&!rnwInputHeld?rnwGlobalButtons:0;}
static NSEventModifierFlags rnwModifierFlags(id type,SEL s){(void)type;(void)s;return rnwFocus&&!rnwInputHeld?(NSEventModifierFlags)rnwGlobalModifiers:0;}
static bool rnwButtonState(CGEventSourceStateID state,CGMouseButton button){(void)state;if(!atomic_load(&rnwEnabled))return CGEventSourceButtonState(state,button);return rnwFocus&&!rnwInputHeld&&button<32&&(rnwGlobalButtons&(1u<<button));}
static bool rnwKeyState(CGEventSourceStateID state,CGKeyCode key){(void)state;if(!atomic_load(&rnwEnabled))return CGEventSourceKeyState(state,key);return rnwFocus&&!rnwInputHeld&&key<256&&(atomic_load(&rnwKeyBits[key/64])&(UINT64_C(1)<<(key%64)));}
__attribute__((used))static const struct{const void *replacement,*original;}rnwButtonInterpose __attribute__((section("__DATA,__interpose")))={(const void*)rnwButtonState,(const void*)CGEventSourceButtonState},rnwKeyInterpose __attribute__((section("__DATA,__interpose")))={(const void*)rnwKeyState,(const void*)CGEventSourceKeyState};
static NSEvent *rnwCurrent(id app,SEL s){return rnwCurrentEvent?:((id(*)(id,SEL))rnwCurrentEventOriginal)(app,s);}
static void rnwAppSendEvent(NSApplication *app,SEL selector,NSEvent *event){
 if(!event)return;
 NSDictionary *data=rnwPayload(event);RNWWindow *r=data?rnwByID[data[@"window"]]:nil;if(data&&(!r||r.closed||[data[@"generation"]unsignedLongLongValue]!=r.generation))return;
 if(!r){NSInteger number=event.windowNumber;for(RNWWindow *candidate in rnwByID.allValues)if(number>0&&candidate.window&&!candidate.closed&&candidate.window.windowNumber==number){r=candidate;break;}if(r){data=@{@"window":@(r.identity),@"generation":@(r.generation),@"point":[NSValue valueWithPoint:event.locationInWindow]};objc_setAssociatedObject(event,&rnwEventKey,data,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}}
 if(!r||r.closed){((void(*)(id,SEL,id))rnwSendEventOriginal)(app,selector,event);return;}
 const char *routingTrace=getenv("READY_NATIVE_WINDOW_TRACE");if(routingTrace&&event.type==NSEventTypeLeftMouseDown)fprintf(stderr,"{\"type\":\"native-event-dispatch\",\"tagged\":%s}\n",data?"true":"false");
 rnwApplyEventState(event);RNWMenu *openMenu=rnwMenus.lastObject;if(openMenu){if(event.type==NSEventTypeKeyDown){[openMenu key:event];return;}if(event.type==NSEventTypeLeftMouseDown&&r.window!=openMenu.panel){openMenu.finished=YES;openMenu.selected=-1;return;}}NSWindow *window=r.window;NSPoint point=[data[@"point"]pointValue];NSView *hit=[window.contentView hitTest:point]?:window.contentView;
 if(event.type==NSEventTypeLeftMouseDown&&[hit isKindOfClass:NSPopUpButton.class]){NSPopUpButton *popup=(NSPopUpButton*)hit;rnwPresentMenu(popup.menu,popup,NSMakePoint(0,0),popup);return;}
 if(event.type==NSEventTypeLeftMouseDown&&[hit isKindOfClass:NSButton.class]){NSButton *button=(NSButton*)hit;if(button.enabled){r.pressedButton=button;[button highlight:YES];[button displayIfNeeded];[CATransaction flush];}return;}
 if(event.type==NSEventTypeLeftMouseDragged&&r.pressedButton){NSButton *button=r.pressedButton;[button highlight:NSPointInRect([button convertPoint:point fromView:window.contentView],button.bounds)];[button displayIfNeeded];return;}
 if(event.type==NSEventTypeLeftMouseUp&&r.pressedButton){NSButton *button=r.pressedButton;r.pressedButton=nil;BOOL inside=NSPointInRect([button convertPoint:point fromView:window.contentView],button.bounds);[button highlight:NO];if(inside&&button.enabled)[button performClick:nil];return;}

 SEL action=NULL;
 switch(event.type){
  case NSEventTypeLeftMouseDown:action=@selector(mouseDown:);break;case NSEventTypeLeftMouseUp:action=@selector(mouseUp:);break;
  case NSEventTypeRightMouseDown:action=@selector(rightMouseDown:);break;case NSEventTypeRightMouseUp:action=@selector(rightMouseUp:);break;
  case NSEventTypeOtherMouseDown:action=@selector(otherMouseDown:);break;case NSEventTypeOtherMouseUp:action=@selector(otherMouseUp:);break;
  case NSEventTypeLeftMouseDragged:action=@selector(mouseDragged:);break;case NSEventTypeRightMouseDragged:action=@selector(rightMouseDragged:);break;case NSEventTypeOtherMouseDragged:action=@selector(otherMouseDragged:);break;
  case NSEventTypeMouseMoved:action=@selector(mouseMoved:);break;case NSEventTypeScrollWheel:action=@selector(scrollWheel:);break;
  case NSEventTypeKeyDown:{
   if(event.keyCode==36&&!(event.modifierFlags&NSEventModifierFlagCommand)){NSView *control=window.defaultButtonCell.controlView;if([control respondsToSelector:@selector(performClick:)]){[(NSControl*)control performClick:nil];return;}}
   if([window performKeyEquivalent:event])return;hit=(NSView*)(window.firstResponder&&window.firstResponder!=window?window.firstResponder:window.contentView);action=@selector(keyDown:);break;}
  case NSEventTypeKeyUp:hit=(NSView*)(window.firstResponder&&window.firstResponder!=window?window.firstResponder:window.contentView);action=@selector(keyUp:);break;
  case NSEventTypeFlagsChanged:hit=(NSView*)(window.firstResponder&&window.firstResponder!=window?window.firstResponder:window.contentView);action=@selector(flagsChanged:);break;
  default:((void(*)(id,SEL,id))rnwSendEventOriginal)(app,selector,event);return;
 }
 if(action&&[hit respondsToSelector:action])((void(*)(id,SEL,id))objc_msgSend)(hit,action,event);
}
static void rnwPumpEvents(void){
 if([NSRunLoop.currentRunLoop.currentMode isEqualToString:NSEventTrackingRunLoopMode])return;
 unsigned count=0;while(rnwEvents.count&&count++<512){NSEvent *event=rnwTakeEvent(NSEventMaskAny,YES);NSEvent *previous=rnwCurrentEvent;rnwCurrentEvent=event;[NSApp sendEvent:event];rnwCurrentEvent=previous;}
 if(rnwSelected.visible&&!rnwSelected.renderer)[NSApp updateWindows];
}
static void rnwDeliver(RNWWindow *record,RHGInput input){
 if(!record||record.closed||!record.visible)return;
 if(input.type==RHG_FOCUS){
  if(input.keyCode==3){rnwInputHeld=NO;if(input.button==1&&input.modifiers){RHGRequest q={.frameID=input.modifiers};rnwExchange(&q,sizeof q,RHG_POINTER_RESTORE,NULL);}return;}
  if(input.keyCode!=1){
   rnwGlobalButtons=0;rnwGlobalModifiers=0;for(unsigned i=0;i<4;i++)atomic_store(&rnwKeyBits[i],0);
   pthread_mutex_lock(&rnwGLMutex);rnwDX=rnwDY=0;pthread_mutex_unlock(&rnwGLMutex);
   for(NSData *data in record.keys.allValues){RHGInput up;[data getBytes:&up length:sizeof up];up.type=RHG_KEY_UP;up.modifiers=0;up.timestamp=input.timestamp;rnwDeliver(record,up);} [record.keys removeAllObjects];
   uint32_t held=record.buttons;for(unsigned b=0;b<32;b++)if(held&(1u<<b)){RHGInput up={.type=RHG_MOUSE_UP,.button=b,.x=record.pointer.x/fmax(1,record.window.contentView.bounds.size.width),.y=1-record.pointer.y/fmax(1,record.window.contentView.bounds.size.height),.timestamp=input.timestamp};rnwDeliver(record,up);}
   for(NSData *data in record.flags.allValues){RHGInput clear;[data getBytes:&clear length:sizeof clear];clear.modifiers=0;clear.timestamp=input.timestamp;rnwDeliver(record,clear);}[record.flags removeAllObjects];
  }
  if(input.keyCode==2){rnwInputHeld=YES;rnwGlobalButtons=0;rnwGlobalModifiers=0;for(unsigned i=0;i<4;i++)atomic_store(&rnwKeyBits[i],0);pthread_mutex_lock(&rnwGLMutex);rnwDX=rnwDY=0;pthread_mutex_unlock(&rnwGLMutex);record.buttons=record.queuedButtons=0;[record.pressedKeys removeAllObjects];record.modifiers=0;return;}
  rnwInputHeld=input.keyCode!=1;rnwFocus=input.keyCode==1;rnwRestoringPointer=input.keyCode==1&&input.button==1&&input.modifiers;
  rnwFocusWindow(record,rnwFocus);
  rnwNotifyApplicationFocus();rnwRestoringPointer=NO;
  if(rnwFocus&&!rnwActivity)rnwActivity=[NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiated|NSActivityLatencyCritical reason:@"Ready hosted foreground game"];
  if(!rnwFocus&&rnwActivity){[NSProcessInfo.processInfo endActivity:rnwActivity];rnwActivity=nil;}if(input.keyCode==1&&input.button==1&&input.modifiers){RHGRequest q={.frameID=input.modifiers};rnwExchange(&q,sizeof q,RHG_POINTER_RESTORE,NULL);}return;}
 if(input.type==RHG_OVERLAY_STATE||input.type==RHG_OVERLAY_ANIMATE){rnwGLOverlayInput(record,input);return;}
 NSWindow *window=record.window;NSRect bounds=window.contentView.bounds;NSPoint point=NSMakePoint(input.x*bounds.size.width,(1-input.y)*bounds.size.height);if(input.type>=RHG_MOUSE_MOVE&&input.type<=RHG_SCROLL){if(input.type==RHG_MOUSE_MOVE&&(input.deltaX!=0||input.deltaY!=0))atomic_store(&rnwCursorUntilMoved,false);record.pointer=point;record.cursorX=input.x;record.cursorY=input.y;}
 if(input.type>=RHG_MOUSE_MOVE&&input.type<=RHG_SCROLL){pthread_mutex_lock(&rnwPointerMutex);RHGWineRequest q=record.prior;if(q.logicalWidth>0){rnwVirtualQuartz=CGPointMake(q.x+input.x*q.logicalWidth,q.y+input.y*q.logicalHeight);rnwHavePointer=YES;}pthread_mutex_unlock(&rnwPointerMutex);}
 NSEvent *event=nil;NSEventModifierFlags flags=(NSEventModifierFlags)input.modifiers;
 if(input.type==RHG_KEY_DOWN)record.keys[@(input.keyCode)]=[NSData dataWithBytes:&input length:sizeof input];
 if(input.type==RHG_KEY_UP)[record.keys removeObjectForKey:@(input.keyCode)];
 if(input.type==RHG_FLAGS&&input.modifiers)record.flags[@(input.keyCode)]=[NSData dataWithBytes:&input length:sizeof input];
 if(input.type==RHG_FLAGS&&!input.modifiers)[record.flags removeAllObjects];
 if(input.type==RHG_MOUSE_DOWN&&input.button<32)record.queuedButtons|=1u<<input.button;if(input.type==RHG_MOUSE_UP&&input.button<32)record.queuedButtons&=~(1u<<input.button);
 if(input.type==RHG_KEY_DOWN||input.type==RHG_KEY_UP||input.type==RHG_FLAGS){
  NSString *characters=[[NSString alloc]initWithBytes:input.characters length:MIN(input.charactersLength,sizeof input.characters) encoding:NSUTF8StringEncoding]?:@"";
  NSEventType type=input.type==RHG_KEY_DOWN?NSEventTypeKeyDown:input.type==RHG_KEY_UP?NSEventTypeKeyUp:NSEventTypeFlagsChanged;
  event=[NSEvent keyEventWithType:type location:point modifierFlags:flags timestamp:input.timestamp windowNumber:window.windowNumber context:nil characters:characters charactersIgnoringModifiers:characters isARepeat:input.repeat keyCode:(unsigned short)input.keyCode];
 }else if(input.type>=RHG_MOUSE_MOVE&&input.type<=RHG_MOUSE_UP){
  NSEventType type=input.type==RHG_MOUSE_MOVE?(record.queuedButtons&1?NSEventTypeLeftMouseDragged:record.queuedButtons&2?NSEventTypeRightMouseDragged:record.queuedButtons?NSEventTypeOtherMouseDragged:NSEventTypeMouseMoved):input.type==RHG_MOUSE_DOWN?(input.button==0?NSEventTypeLeftMouseDown:input.button==1?NSEventTypeRightMouseDown:NSEventTypeOtherMouseDown):(input.button==0?NSEventTypeLeftMouseUp:input.button==1?NSEventTypeRightMouseUp:NSEventTypeOtherMouseUp);
  event=[NSEvent mouseEventWithType:type location:point modifierFlags:flags timestamp:input.timestamp windowNumber:window.windowNumber context:nil eventNumber:0 clickCount:MAX(1,input.clickCount) pressure:input.type==RHG_MOUSE_UP?0:1];
  pthread_mutex_lock(&rnwGLMutex);rnwDX+=input.deltaX;rnwDY+=input.deltaY;pthread_mutex_unlock(&rnwGLMutex);
 }else if(input.type==RHG_SCROLL){CGEventRef cg=RHGCreateScrollEvent(&input);if(cg){CGEventSetFlags(cg,(CGEventFlags)flags);event=[NSEvent eventWithCGEvent:cg];CFRelease(cg);}}
 if(!event)return;
 NSDictionary *payload=@{@"generation":@(record.generation),@"kind":@(input.type),@"button":@(input.button),@"key":@(input.keyCode),@"modifiers":@(input.modifiers),@"window":@(record.identity),@"point":[NSValue valueWithPoint:point],@"dx":@(input.deltaX),@"dy":@(input.deltaY)};
 objc_setAssociatedObject(event,&rnwEventKey,payload,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 uint64_t token=UINT64_C(0x524e570000000000)|(++rnwEventSequence&UINT64_C(0xffffffffff));CGEventRef raw=event.CGEvent;if(raw){CGEventSetIntegerValueField(raw,kCGEventSourceUserData,(int64_t)token);if(input.type>=RHG_MOUSE_MOVE&&input.type<=RHG_SCROLL){RHGWineRequest geometry=record.prior;CGEventSetLocation(raw,CGPointMake(geometry.x+input.x*geometry.logicalWidth,geometry.y+input.y*geometry.logicalHeight));CGEventSetIntegerValueField(raw,kCGMouseEventWindowUnderMousePointer,window.windowNumber);CGEventSetIntegerValueField(raw,kCGMouseEventWindowUnderMousePointerThatCanHandleThisEvent,window.windowNumber);}}
 rnwEventData[@(token)]=payload;[rnwEventOrder addObject:@(token)];while(rnwEventOrder.count>512){[rnwEventData removeObjectForKey:rnwEventOrder.firstObject];[rnwEventOrder removeObjectAtIndex:0];}
 const char *trace=getenv("READY_NATIVE_WINDOW_TRACE");static unsigned traces=0;
 if(trace&&!strcmp(trace,"1")&&traces++<24){NSView *hit=[window.contentView hitTest:point];fprintf(stderr,"{\"type\":\"native-window-input\",\"kind\":%u,\"window\":%llu,\"x\":%.2f,\"y\":%.2f,\"key\":%s,\"bound\":%s,\"hit\":\"%s\",\"eventClass\":\"%s\"}\n",input.type,(unsigned long long)record.identity,point.x,point.y,window.keyWindow?"true":"false",event.window==window?"true":"false",NSStringFromClass(hit.class).UTF8String?:"nil",NSStringFromClass(event.class).UTF8String?:"nil");}
 if(rnwEvents.count>=512)rnwFail("native-input-queue-full");[rnwEvents addObject:event];

}
static void rnwRequestLauncherReturn(void){
 rnwMain(^{RNWWindow*r=rnwSelected;if(rnwLauncherReturnSent||!r||r.closed||!r.visible||r.renderer||!rnwFocus||rnwInputHeld||NSApp.modalWindow)return;
  rnwLauncherReturnSent=YES;RHGInput key={.type=RHG_KEY_DOWN,.keyCode=36,.charactersLength=1,.characters={'\r'},.timestamp=CACurrentMediaTime()};rnwDeliver(r,key);key.type=RHG_KEY_UP;rnwDeliver(r,key);rnwPumpEvents();fprintf(stderr,"{\"type\":\"cursor-diagnostic-launcher\",\"returnDelivered\":true,\"globalInputPosted\":false}\n");
 });
}
static void rnwRefreshBackdropWorkLocked(void){
 BOOL work=NO,geometry=NO;for(RNWWindow*r in rnwGLRecords.allValues){if(!r.closed&&!r.blurUnavailable&&(r.blurRequested||r.blurAnimated))work=YES;if(!r.closed&&r.glTracePending)geometry=YES;}atomic_store(&rnwBackdropWork,work);atomic_store(&rnwGeometryWork,geometry);
}
static void rnwGLNotify(RNWWindow*record,uint32_t op,uint64_t epoch){
 rnwMain(^{
  pthread_mutex_lock(&rnwGLMutex);BOOL current=!record.closed&&record.registered&&record.blurEpoch==epoch;RHGWineRequest prior=record.prior;pthread_mutex_unlock(&rnwGLMutex);
  if(!current)return;RHGWineRequest q={.sessionVersion=RHG_WINE_SESSION_VERSION,.op=op,.windowID=record.identity,.generation=record.generation,.contextID=prior.contextID,.ownerID=epoch};BOOL accepted=rnwExchange(&q,sizeof q,op,NULL);if(getenv("READY_NATIVE_WINDOW_TRACE"))fprintf(stderr,"{\"type\":\"native-opengl-blur\",\"state\":\"%s\",\"epoch\":%llu,\"accepted\":%s}\n",op==RHG_WINE_BLUR_PREPARED?"prepared":op==RHG_WINE_BLUR_READY?"ready":"unavailable",(unsigned long long)epoch,accepted?"true":"false");
 });
}
static void rnwGLUnavailable(RNWWindow*record,uint64_t epoch){
 pthread_mutex_lock(&rnwGLMutex);BOOL current=!record.closed&&record.blurEpoch==epoch&&!record.blurUnavailable;if(current){record.blurUnavailable=YES;record.blurRequested=NO;record.blurAnimated=NO;}rnwRefreshBackdropWorkLocked();pthread_mutex_unlock(&rnwGLMutex);
 if(current)rnwGLNotify(record,RHG_WINE_BLUR_UNAVAILABLE,epoch);
}
static void rnwGLOverlayInput(RNWWindow*record,RHGInput input){
 uint64_t epoch=input.modifiers;if(!record.renderer||!epoch||input.keyCode>1)return;
 BOOL prepared=NO,unavailable=NO;
 pthread_mutex_lock(&rnwGLMutex);
 if(epoch<record.blurEpoch){pthread_mutex_unlock(&rnwGLMutex);return;}
 if(input.type==RHG_OVERLAY_STATE){
  record.blurEpoch=epoch;record.blurRequested=input.keyCode&&input.button;record.blurAnimated=NO;record.blurFence=NO;record.blurReady=NO;record.blurUnavailable=NO;record.blurPrepared=NO;
  if(record.blurRequested){prepared=record.glBlurSupported;unavailable=!prepared;record.blurPrepared=prepared;}
 }else{
  if(!isfinite(input.timestamp)||!isfinite(input.x)||!isfinite(input.deltaX)||input.x<0||input.x>1||input.deltaX<0||input.deltaX>1||input.timestamp<CACurrentMediaTime()-10||input.timestamp>CACurrentMediaTime()+10){pthread_mutex_unlock(&rnwGLMutex);return;}
  if(input.timestamp>=record.blurTransition.began)record.blurPreviousTransition=record.blurTransition;
  record.blurTransition=(RHGOverlayTransition){input.x,input.keyCode?1:0,input.timestamp,input.deltaX};record.blurEpoch=epoch;record.blurAnimated=YES;record.blurFence=NO;record.blurReady=NO;
 }
 rnwRefreshBackdropWorkLocked();pthread_mutex_unlock(&rnwGLMutex);
 if(unavailable){rnwGLUnavailable(record,epoch);return;}
 if(prepared){rnwGLNotify(record,RHG_WINE_BLUR_PREPARED,epoch);
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW,1200*NSEC_PER_MSEC),dispatch_get_main_queue(),^{pthread_mutex_lock(&rnwGLMutex);BOOL missing=record.blurEpoch==epoch&&record.blurRequested&&!record.blurReady&&!record.blurUnavailable;pthread_mutex_unlock(&rnwGLMutex);if(missing)rnwGLUnavailable(record,epoch);});}
}
static void rnwGLTrace(RNWWindow*record,const GLint viewport[4]){
 if(!getenv("READY_NATIVE_WINDOW_TRACE"))return;
 pthread_mutex_lock(&rnwGLMutex);BOOL capped=record.closed||record.glGeometryRows>=16;if(capped){record.traceWidth=record.drawableWidth;record.traceHeight=record.drawableHeight;record.glTracePending=NO;rnwRefreshBackdropWorkLocked();}pthread_mutex_unlock(&rnwGLMutex);if(capped)return;
 int x=viewport[0],y=viewport[1],width=viewport[2],height=viewport[3];
#ifdef READY_NATIVE_GL_FIXTURE
 atomic_fetch_add(&rnwGeometryDispatches,1);
#endif
 rnwMain(^{pthread_mutex_lock(&rnwGLMutex);BOOL capped=record.closed||record.glGeometryRows>=16;record.traceWidth=record.drawableWidth;record.traceHeight=record.drawableHeight;record.glTracePending=NO;if(!capped)record.glGeometryRows++;uint32_t dw=record.drawableWidth,dh=record.drawableHeight;BOOL high=record.highResolution;rnwRefreshBackdropWorkLocked();pthread_mutex_unlock(&rnwGLMutex);if(capped)return;
  fprintf(stderr,"{\"type\":\"native-opengl-geometry\",\"sample\":%u,\"logicalWidth\":%.2f,\"logicalHeight\":%.2f,\"drawableWidth\":%u,\"drawableHeight\":%u,\"highResolution\":%s,\"resolutionPolicyKnown\":%s,\"backingOverride\":%s,\"viewport\":[%d,%d,%d,%d]}\n",record.glGeometryRows,record.rendererView.bounds.size.width,record.rendererView.bounds.size.height,dw,dh,high?"true":"false",record.resolutionPolicyKnown?"true":"false",record.backingOverride?"true":"false",x,y,width,height);
 });
}
static void rnwGLBlurBeforeFlush(CGLContextObj gl){
 if((!atomic_load(&rnwBackdropWork)&&!atomic_load(&rnwGeometryWork))||CGLGetCurrentContext()!=gl)return;
 NSValue*key=[NSValue valueWithPointer:gl];pthread_mutex_lock(&rnwGLMutex);RNWWindow*r=rnwGLRecords[key];RNWGLBackdrop*renderer=rnwGLBackdrops[key].value;BOOL trace=r.glTracePending&&r.glGeometryRows<16;if(r.glTracePending&&!trace){r.glTracePending=NO;r.traceWidth=r.drawableWidth;r.traceHeight=r.drawableHeight;rnwRefreshBackdropWorkLocked();}uint64_t epoch=r.blurEpoch;BOOL active=r&&!r.closed&&!r.blurUnavailable&&r.blurAnimated;RHGOverlayTransition current=r.blurTransition,prior=r.blurPreviousTransition;uint32_t width=r.drawableWidth,height=r.drawableHeight;pthread_mutex_unlock(&rnwGLMutex);
 if(trace){GLint viewport[4]={0};
#ifdef READY_NATIVE_GL_FIXTURE
 atomic_fetch_add(&rnwGeometryQueries,1);
#endif
 glGetIntegerv(GL_VIEWPORT,viewport);rnwGLTrace(r,viewport);}
 if(!active)return;double opacity=RHGOverlayTransitionTrackValue(current,prior,CACurrentMediaTime());
 if(opacity<=0.00001){if(current.to==0&&CACurrentMediaTime()>=current.began+current.duration){pthread_mutex_lock(&rnwGLMutex);if(r.blurEpoch==epoch){r.blurAnimated=NO;r.blurRequested=NO;}rnwRefreshBackdropWorkLocked();pthread_mutex_unlock(&rnwGLMutex);}return;}
 GLint overrideEnabled=0,overrideSize[2]={0};if(CGLIsEnabled(gl,kCGLCESurfaceBackingSize,&overrideEnabled)==kCGLNoError&&overrideEnabled&&CGLGetParameter(gl,kCGLCPSurfaceBackingSize,overrideSize)==kCGLNoError&&overrideSize[0]>0&&overrideSize[1]>0){width=(uint32_t)overrideSize[0];height=(uint32_t)overrideSize[1];}
 uint64_t before=renderer.encodedFrames;if(!renderer||![renderer encodeWidth:width height:height opacity:(float)opacity]){rnwGLUnavailable(r,epoch);return;}
 pthread_mutex_lock(&rnwGLMutex);BOOL arm=r.blurEpoch==epoch&&!r.blurReady&&!r.blurFence&&renderer.encodedFrames>before;if(arm)r.blurFence=YES;pthread_mutex_unlock(&rnwGLMutex);if(arm)[renderer beginCompletion];
}
static void rnwGLBeforeFlush(CGLContextObj gl){
 rnwGLBlurBeforeFlush(gl);
 if(atomic_load(&rnwCursorDrawEnabled)&&atomic_load(&rnwCursorWork)&&!atomic_load(&rnwCursorHideCount)&&!atomic_load(&rnwCursorUntilMoved)&&rnwFocus&&!rnwInputHeld&&CGLGetCurrentContext()==gl){
  pthread_mutex_lock(&rnwGLMutex);NSValue*key=[NSValue valueWithPointer:gl];RNWWindow*r=rnwGLRecords[key];RNWGLBackdrop*renderer=rnwGLBackdrops[key].value;uint32_t width=r.drawableWidth,height=r.drawableHeight;BOOL allowed=r&&!r.closed&&!r.blurRequested&&!r.blurAnimated;pthread_mutex_unlock(&rnwGLMutex);
  if(allowed&&r.cursorPixels){
   GLint enabled=0,size[2]={0};if(CGLIsEnabled(gl,kCGLCESurfaceBackingSize,&enabled)==kCGLNoError&&enabled&&CGLGetParameter(gl,kCGLCPSurfaceBackingSize,size)==kCGLNoError&&size[0]>0&&size[1]>0){width=size[0];height=size[1];}
   uint64_t started=rnwCursorProfile?clock_gettime_nsec_np(CLOCK_UPTIME_RAW):0;
   BOOL encoded=[renderer cursorImage:r.cursorPixels x:r.cursorX y:r.cursorY canvas:CGSizeMake(r.cursorCanvasWidth,r.cursorCanvasHeight) width:width height:height];
   if(rnwCursorProfile){atomic_fetch_add(&rnwProfileCursorCalls,1);atomic_fetch_add(&rnwProfileCursorNs,clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-started);}
   if(encoded&&!r.cursorDrawn){r.cursorDrawn=YES;fprintf(stderr,"{\"type\":\"game-cursor\",\"path\":\"opengl-in-frame\",\"firstDrawEncoded\":true,\"physicalCursorShown\":false,\"window\":%llu}\n",(unsigned long long)r.identity);}
  }
 }
 if(ReadyMetricsGetMode() == READY_METRICS_MODE_HUD && CGLGetCurrentContext() == gl){
  NSValue*key=[NSValue valueWithPointer:gl];
  pthread_mutex_lock(&rnwGLMutex);
  RNWWindow*r=rnwGLRecords[key];
  RNWGLBackdrop*renderer=rnwGLBackdrops[key].value;
  uint32_t width=r.drawableWidth,height=r.drawableHeight;
  pthread_mutex_unlock(&rnwGLMutex);
  GLint enabled=0,size[2]={0};
  if(CGLIsEnabled(gl,kCGLCESurfaceBackingSize,&enabled)==kCGLNoError&&enabled&&CGLGetParameter(gl,kCGLCPSurfaceBackingSize,size)==kCGLNoError&&size[0]>0&&size[1]>0){
   width=size[0];height=size[1];
  }
  if(width==0||height==0){
   GLint vp[4]={0};glGetIntegerv(GL_VIEWPORT,vp);
   if(vp[2]>0&&vp[3]>0){width=vp[2];height=vp[3];}
  }
  if(renderer&&width>0&&height>0){
   uint64_t started=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
   [renderer drawHUDWithPixels:ReadyMetricsGetHudPixels() width:(GLsizei)ReadyMetricsGetHudWidth() height:(GLsizei)ReadyMetricsGetHudHeight() screenWidth:(GLsizei)width screenHeight:(GLsizei)height];
   ReadyMetricsRecordHudCost(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-started);
  }
 }
}
static void rnwGLAfterFlush(CGLContextObj gl,CGLError result){
 if(!atomic_load(&rnwBackdropWork)||CGLGetCurrentContext()!=gl)return;
 NSValue*key=[NSValue valueWithPointer:gl];pthread_mutex_lock(&rnwGLMutex);RNWWindow*r=rnwGLRecords[key];RNWGLBackdrop*renderer=rnwGLBackdrops[key].value;uint64_t epoch=r.blurEpoch;BOOL pending=r&&!r.closed&&r.blurFence&&!r.blurReady&&!r.blurUnavailable;pthread_mutex_unlock(&rnwGLMutex);if(!pending)return;
 if(result!=kCGLNoError){rnwGLUnavailable(r,epoch);return;}int complete=[renderer completion];if(complete<0){rnwGLUnavailable(r,epoch);return;}if(!complete)return;
 pthread_mutex_lock(&rnwGLMutex);BOOL current=r.blurEpoch==epoch&&!r.blurUnavailable;if(current)r.blurReady=YES;pthread_mutex_unlock(&rnwGLMutex);if(current)rnwGLNotify(r,RHG_WINE_BLUR_READY,epoch);
}
static void rnwGLPresented(CGLContextObj gl){
 if(!atomic_load(&rnwNeedGL)||CGLGetCurrentContext()!=gl)return;
 pthread_mutex_lock(&rnwGLMutex);RNWWindow *record=rnwGLRecords[[NSValue valueWithPointer:gl]];
 BOOL first=record&&!record.closed&&!record.rendererReady&&!record.firstGLQueued;if(first)record.firstGLQueued=YES;
 pthread_mutex_unlock(&rnwGLMutex);if(!first)return;
 glFinish();pthread_mutex_lock(&rnwGLMutex);RNWGLBackdrop*renderer=rnwGLBackdrops[[NSValue valueWithPointer:gl]].value;pthread_mutex_unlock(&rnwGLMutex);BOOL supported=record.renderer&&[renderer prepare];GLint viewport[4]={0};if(getenv("READY_NATIVE_WINDOW_TRACE"))glGetIntegerv(GL_VIEWPORT,viewport);
 pthread_mutex_lock(&rnwGLMutex);record.glBlurSupported=supported;record.rendererReady=YES;pthread_mutex_unlock(&rnwGLMutex);
 int vx=viewport[0],vy=viewport[1],vw=viewport[2],vh=viewport[3];
 CFRunLoopPerformBlock(CFRunLoopGetMain(),kCFRunLoopCommonModes,^{if(!record.closed){if(supported&&!rnwLiveOverlayRegistered){rnwSend((RHGWineRequest){.op=RHG_WINE_HELLO,.windowsPID=getpid(),.flags=RHG_WINE_CLIENT_SOURCE_GEOMETRY|RHG_WINE_CLIENT_INPUT_GATE|RHG_WINDOW_CLIENT_NATIVE_APPKIT|RHG_WINE_CLIENT_LIVE_OVERLAY},NULL);rnwLiveOverlayRegistered=YES;}record.presented=NO;rnwPublish(record);GLint captured[4]={vx,vy,vw,vh};rnwGLTrace(record,captured);}});CFRunLoopWakeUp(CFRunLoopGetMain());
 pthread_mutex_lock(&rnwGLMutex);BOOL pending=NO;for(RNWWindow*r in rnwGLRecords.allValues)if(!r.closed&&!r.rendererReady){pending=YES;break;}atomic_store(&rnwNeedGL,pending);pthread_mutex_unlock(&rnwGLMutex);
}
static void rnwRegisterGL(NSOpenGLContext *context,NSView *view){
 RNWWindow *record=rnwRecord(view.window,YES);if(!record||objc_getAssociatedObject(context,&rnwGLWindowKey)==record)return;
 NSWindow *window=view.window;BOOL gameRenderer=![window isKindOfClass:NSPanel.class]&&!window.sheetParent&&NSApp.modalWindow!=window;
 if(gameRenderer&&record.registered&&!record.renderer){rnwSend((RHGWineRequest){.op=RHG_WINE_WINDOW_CLOSED,.windowID=record.identity,.generation=record.generation},NULL);record.registered=NO;record.presented=NO;record.generation++;record.cursorHideSynced=0;record.cursorSent=nil;record.priorTitle=nil;}
 record.renderer=gameRenderer;record.associated=rnwDefaultAssociation;record.rendererReady=NO;record.firstGLQueued=NO;record.rendererView=((id(*)(id,SEL))rnwGLViewOriginal)(context,@selector(view))?:view;
 objc_setAssociatedObject(context,&rnwGLWindowKey,record,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 RNWGLBackdrop*backdrop=objc_getAssociatedObject(context,&rnwGLBackdropKey);if(!backdrop){backdrop=[[RNWGLBackdrop alloc]initWithContext:context.CGLContextObj];objc_setAssociatedObject(context,&rnwGLBackdropKey,backdrop,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}RNWWeakBackdrop*weak=[RNWWeakBackdrop new];weak.value=backdrop;
 pthread_mutex_lock(&rnwGLMutex);NSValue*key=[NSValue valueWithPointer:context.CGLContextObj];rnwGLRecords[key]=record;rnwGLBackdrops[key]=weak;if(record.renderer)atomic_store(&rnwProfileContext,(uintptr_t)context.CGLContextObj);atomic_store(&rnwNeedGL,true);pthread_mutex_unlock(&rnwGLMutex);
}
static void rnwGLBeforeFlush(CGLContextObj gl);
static void rnwGLAfterFlush(CGLContextObj gl,CGLError result);
static CGLError rnwFlush(CGLContextObj gl){
 if(rnwCursorProfile&&(uintptr_t)gl==atomic_load(&rnwProfileContext))atomic_fetch_add(&rnwProfileFrames,1);
 ReadyMetricsMode mode=ReadyMetricsGetMode();
 uint64_t beginNs=(mode!=READY_METRICS_MODE_DISABLED)?clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW):0;
 if(!atomic_load(&rnwNeedGL)&&!atomic_load(&rnwBackdropWork)&&!atomic_load(&rnwGeometryWork)&&(!atomic_load(&rnwCursorWork)||atomic_load(&rnwCursorHideCount)||atomic_load(&rnwCursorUntilMoved))){
  if(mode == READY_METRICS_MODE_HUD){
   @autoreleasepool{
    rnwGLBeforeFlush(gl);
   }
  }
  CGLError res=CGLFlushDrawable(gl);
  if(mode!=READY_METRICS_MODE_DISABLED&&res==kCGLNoError){
   uint64_t endNs=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
   ReadyMetricsRecordSwap(endNs>=beginNs?(endNs-beginNs):0);
  }
  return res;
 }
 @autoreleasepool{
  rnwGLBeforeFlush(gl);
  CGLError result=CGLFlushDrawable(gl);
  if(result==kCGLNoError){
   rnwGLPresented(gl);
   if(mode!=READY_METRICS_MODE_DISABLED){
    uint64_t endNs=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    ReadyMetricsRecordSwap(endNs>=beginNs?(endNs-beginNs):0);
   }
  }
  rnwGLAfterFlush(gl,result);
  return result;
 }
}
__attribute__((used)) static const struct {const void *replacement,*original;} rnwFlushInterpose __attribute__((section("__DATA,__interpose")))={(const void*)&rnwFlush,(const void*)&CGLFlushDrawable};
static void rnwSetGLView(NSOpenGLContext *context,SEL s,NSView *view){
 if(rnwInternal||!view){((void(*)(id,SEL,id))rnwSetViewOriginal)(context,s,view);return;}
 NSView *actual=view;NSNumber*policy=objc_getAssociatedObject(view,&rnwResolutionPolicyKey);BOOL knownPolicy=[view isKindOfClass:NSOpenGLView.class]||policy!=nil;BOOL high=policy?policy.boolValue:view.wantsBestResolutionOpenGLSurface;GLint overrideEnabled=0,overrideSize[2]={0};BOOL explicitBacking=CGLIsEnabled(context.CGLContextObj,kCGLCESurfaceBackingSize,&overrideEnabled)==kCGLNoError&&overrideEnabled&&CGLGetParameter(context.CGLContextObj,kCGLCPSurfaceBackingSize,overrideSize)==kCGLNoError&&overrideSize[0]>0&&overrideSize[1]>0;
 rnwInternal=YES;view.wantsLayer=YES;rnwInternal=NO;
 if(![view isKindOfClass:NSOpenGLView.class]){
  NSOpenGLView *child=objc_getAssociatedObject(view,&rnwRendererViewKey);
  if(!child){child=[[RNWRendererView alloc]initWithFrame:view.bounds pixelFormat:context.pixelFormat];child.autoresizingMask=NSViewWidthSizable|NSViewHeightSizable;rnwInternal=YES;child.wantsLayer=YES;if(knownPolicy)child.wantsBestResolutionOpenGLSurface=high;rnwInternal=NO;[view addSubview:child positioned:NSWindowBelow relativeTo:nil];objc_setAssociatedObject(view,&rnwRendererViewKey,child,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
  rnwInternal=YES;[child setOpenGLContext:context];rnwInternal=NO;actual=child;
 }
 actual.wantsLayer=YES;((void(*)(id,SEL,id))rnwSetViewOriginal)(context,s,actual);
 if(explicitBacking){CGLSetParameter(context.CGLContextObj,kCGLCPSurfaceBackingSize,overrideSize);CGLEnable(context.CGLContextObj,kCGLCESurfaceBackingSize);}
 [rnwPendingGL setObject:view forKey:context];RNWWeakView *weak=[RNWWeakView new];weak.view=view;objc_setAssociatedObject(context,&rnwGLViewKey,weak,OBJC_ASSOCIATION_RETAIN_NONATOMIC);rnwRegisterGL(context,view);RNWWindow*record=rnwRecord(view.window,NO);record.rendererView=actual;record.resolutionPolicyKnown=knownPolicy;
}
static void rnwSetResolutionPolicy(NSView*view,SEL selector,BOOL value){if(!rnwInternal)objc_setAssociatedObject(view,&rnwResolutionPolicyKey,@(value),OBJC_ASSOCIATION_RETAIN_NONATOMIC);((void(*)(id,SEL,BOOL))rnwResolutionPolicyOriginal)(view,selector,value);}
static id rnwGLView(NSOpenGLContext *context,SEL s){RNWWeakView *weak=objc_getAssociatedObject(context,&rnwGLViewKey);id view=weak.view;return view?:((id(*)(id,SEL))rnwGLViewOriginal)(context,s);}
static IMP rnwHook(Class type,SEL selector,IMP replacement){Method method=class_getInstanceMethod(type,selector);if(!method)rnwFail("missing-framework-selector");IMP previous=method_getImplementation(method);class_addMethod(type,selector,previous,method_getTypeEncoding(method));method_setImplementation(class_getInstanceMethod(type,selector),replacement);return previous;}
__attribute__((constructor))static void rnwInitialize(void){@autoreleasepool{
 ReadyMetricsInit();
 const char *enabled=getenv("READY_NATIVE_WINDOW_SESSION");if(!enabled||strcmp(enabled,"1"))return;
 atomic_store(&rnwEnabled,true);
 rnwEarlyBackground();
 const char *service=getenv("READY_HOSTED_GAME_SERVICE"),*nonce=getenv("READY_HOSTED_GAME_NONCE");if(!service||strncmp(service,RHG_SERVICE_PREFIX,strlen(RHG_SERVICE_PREFIX))||!nonce||strlen(nonce)!=64)rnwFail("missing-session-capability");
 for(unsigned i=0;i<32;i++){char text[3]={nonce[i*2],nonce[i*2+1],0};char *end=NULL;long value=strtol(text,&end,16);if(!end||*end||value<0||value>255)rnwFail("invalid-session-capability");rnwNonce[i]=(uint8_t)value;}
 rnwCursorProfile=getenv("READY_NATIVE_WINDOW_TRACE")&&!strcmp(getenv("READY_NATIVE_WINDOW_TRACE"),"1");
 rnwMenus=[NSMutableArray new];rnwModals=[NSMutableArray new];rnwEvents=[NSMutableArray new];rnwEventData=[NSMutableDictionary new];rnwEventOrder=[NSMutableArray new];rnwWindows=[NSMapTable weakToStrongObjectsMapTable];rnwByID=[NSMutableDictionary new];rnwGLRecords=[NSMutableDictionary new];rnwGLBackdrops=[NSMutableDictionary new];rnwPendingGL=[NSMapTable weakToWeakObjectsMapTable];
 [NSNotificationCenter.defaultCenter addObserverForName:NSApplicationDidBecomeActiveNotification object:nil queue:nil usingBlock:^(NSNotification*n){if(n.object==NSApp)rnwNotifiedFocus=1;}];
 [NSNotificationCenter.defaultCenter addObserverForName:NSApplicationDidResignActiveNotification object:nil queue:nil usingBlock:^(NSNotification*n){if(n.object==NSApp)rnwNotifiedFocus=0;}];
 CFRunLoopAddCommonMode(CFRunLoopGetMain(),(CFStringRef)NSModalPanelRunLoopMode);CFRunLoopAddCommonMode(CFRunLoopGetMain(),(CFStringRef)NSEventTrackingRunLoopMode);
 if(bootstrap_look_up(bootstrap_port,service,&rnwPeer)||mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&rnwReceive))rnwFail("host-lookup");
 RHGReply reply={0};rnwSend((RHGWineRequest){.op=RHG_WINE_HELLO,.windowsPID=getpid(),.flags=RHG_WINE_CLIENT_SOURCE_GEOMETRY|RHG_WINE_CLIENT_INPUT_GATE|RHG_WINDOW_CLIENT_NATIVE_APPKIT},&reply);
 rnwCursorImages=(reply.framesInFlight&RHG_WINE_HELLO_CURSOR_IMAGES)!=0;
 if(!(reply.framesInFlight&RHG_WINDOW_HELLO_NATIVE_APPKIT))rnwFail("host-native-windows-unavailable");
 rnwOrderOriginal=rnwHook(NSWindow.class,@selector(orderWindow:relativeTo:),(IMP)rnwOrder);
 rnwHook(NSWindow.class,@selector(makeKeyAndOrderFront:),(IMP)rnwFront);rnwHook(NSWindow.class,@selector(orderFront:),(IMP)rnwFront);rnwHook(NSWindow.class,@selector(orderOut:),(IMP)rnwOut);rnwHook(NSWindow.class,@selector(orderFrontRegardless),(IMP)rnwFrontRegardless);
 unsigned classCount=0;Class *classes=objc_copyClassList(&classCount);for(unsigned i=0;i<classCount;i++){for(Class parent=classes[i];parent;parent=class_getSuperclass(parent))if(parent==NSWindow.class){rnwBindOrdering(classes[i]);break;}}free(classes);
 rnwVisibleOriginal=rnwHook(NSWindow.class,@selector(isVisible),(IMP)rnwVisible);rnwKeyOriginal=rnwHook(NSWindow.class,@selector(isKeyWindow),(IMP)rnwKey);rnwMainOriginal=rnwHook(NSWindow.class,@selector(isMainWindow),(IMP)rnwMainWindow);
 rnwHook(NSWindow.class,@selector(occlusionState),(IMP)rnwOcclusion);
 rnwHook(NSView.class,@selector(enterFullScreenMode:withOptions:),(IMP)rnwViewFullscreen);rnwHook(NSView.class,@selector(exitFullScreenModeWithOptions:),(IMP)rnwViewExitFullscreen);rnwHook(NSView.class,@selector(isInFullScreenMode),(IMP)rnwViewIsFullscreen);
 rnwPolicyOriginal=rnwHook(NSApplication.class,@selector(setActivationPolicy:),(IMP)rnwPolicy);rnwRunningActiveOriginal=rnwHook(NSRunningApplication.class,@selector(isActive),(IMP)rnwRunningActive);rnwHook(NSApplication.class,@selector(setPresentationOptions:),(IMP)rnwSetPresentation);rnwHook(NSApplication.class,@selector(presentationOptions),(IMP)rnwGetPresentation);if(class_getInstanceMethod(NSApplication.class,NSSelectorFromString(@"activate")))rnwHook(NSApplication.class,NSSelectorFromString(@"activate"),(IMP)rnwActivateSimple);
 rnwSharedOriginal=rnwHook(object_getClass(NSApplication.class),@selector(sharedApplication),(IMP)rnwShared);rnwFinishLaunchingOriginal=rnwHook(NSApplication.class,@selector(finishLaunching),(IMP)rnwFinishLaunching);
 rnwHook(NSApplication.class,@selector(deactivate),(IMP)rnwActivateSimple);rnwHook(NSApplication.class,@selector(unhideWithoutActivation),(IMP)rnwActivateSimple);rnwHook(NSApplication.class,@selector(unhide:),(IMP)rnwActivateSender);
 rnwMakeKeyOriginal=rnwHook(NSWindow.class,@selector(makeKeyWindow),(IMP)rnwMakeKey);rnwToggleOriginal=rnwHook(NSWindow.class,@selector(toggleFullScreen:),(IMP)rnwToggle);
 rnwHook(NSWindow.class,@selector(becomeKeyWindow),(IMP)rnwMakeKey);rnwHook(NSWindow.class,@selector(resignKeyWindow),(IMP)rnwResignKey);
 rnwInitOriginal=rnwHook(NSWindow.class,@selector(initWithContentRect:styleMask:backing:defer:),(IMP)rnwInit);rnwInitScreenOriginal=rnwHook(NSWindow.class,@selector(initWithContentRect:styleMask:backing:defer:screen:),(IMP)rnwInitScreen);
 if(class_getInstanceMethod(NSOpenGLContext.class,@selector(setFullScreen)))rnwHook(NSOpenGLContext.class,@selector(setFullScreen),(IMP)rnwGLFullscreen);
 rnwSetViewOriginal=rnwHook(NSOpenGLContext.class,@selector(setView:),(IMP)rnwSetGLView);rnwGLViewOriginal=rnwHook(NSOpenGLContext.class,@selector(view),(IMP)rnwGLView);
 if(class_getInstanceMethod(NSView.class,@selector(setWantsBestResolutionOpenGLSurface:)))rnwResolutionPolicyOriginal=rnwHook(NSView.class,@selector(setWantsBestResolutionOpenGLSurface:),(IMP)rnwSetResolutionPolicy);
 rnwHook(NSMenu.class,@selector(popUpMenuPositioningItem:atLocation:inView:),(IMP)rnwMenuPopup);rnwHook(object_getClass(NSMenu.class),@selector(popUpContextMenu:withEvent:forView:),(IMP)rnwContextMenu);rnwMenuCancelOriginal=rnwHook(NSMenu.class,@selector(cancelTracking),(IMP)rnwMenuCancel);
 rnwModalWindowOriginal=rnwHook(NSApplication.class,@selector(modalWindow),(IMP)rnwModalWindow);rnwHook(NSApplication.class,@selector(runModalForWindow:),(IMP)rnwRunModal);rnwStopModalOriginal=rnwHook(NSApplication.class,@selector(stopModal),(IMP)rnwStopModal);rnwStopModalCodeOriginal=rnwHook(NSApplication.class,@selector(stopModalWithCode:),(IMP)rnwStopModalCode);rnwAbortModalOriginal=rnwHook(NSApplication.class,@selector(abortModal),(IMP)rnwAbortModal);rnwHook(NSAlert.class,@selector(runModal),(IMP)rnwAlertModal);
 rnwCurrentEventOriginal=rnwHook(NSApplication.class,@selector(currentEvent),(IMP)rnwCurrent);
 rnwNextEventOriginal=rnwHook(NSApplication.class,@selector(nextEventMatchingMask:untilDate:inMode:dequeue:),(IMP)rnwNextEvent);SEL privateNext=NSSelectorFromString(@"_nextEventMatchingEventMask:untilDate:inMode:dequeue:");Method privateMethod=class_getInstanceMethod(NSApplication.class,privateNext),publicMethod=class_getInstanceMethod(NSApplication.class,@selector(nextEventMatchingMask:untilDate:inMode:dequeue:));if(privateMethod&&!strcmp(method_getTypeEncoding(privateMethod),method_getTypeEncoding(publicMethod)))rnwNextPrivateOriginal=rnwHook(NSApplication.class,privateNext,(IMP)rnwNextEvent);rnwHook(object_getClass(NSEvent.class),@selector(pressedMouseButtons),(IMP)rnwPressedButtons);rnwHook(object_getClass(NSEvent.class),@selector(modifierFlags),(IMP)rnwModifierFlags);
 rnwSendEventOriginal=rnwHook(NSApplication.class,@selector(sendEvent:),(IMP)rnwAppSendEvent);
 rnwHook(NSApplication.class,@selector(keyWindow),(IMP)rnwAppKey);rnwHook(NSApplication.class,@selector(mainWindow),(IMP)rnwAppKey);rnwHook(NSApplication.class,@selector(isActive),(IMP)rnwAppActive);rnwHook(NSApplication.class,@selector(activateIgnoringOtherApps:),(IMP)rnwActivate);
 rnwRunningActivateOriginal=rnwHook(NSRunningApplication.class,@selector(activateWithOptions:),(IMP)rnwRunningActivate);
 if(class_getInstanceMethod(NSRunningApplication.class,@selector(activateFromApplication:options:)))rnwRunningActivateFromOriginal=rnwHook(NSRunningApplication.class,@selector(activateFromApplication:options:),(IMP)rnwRunningActivateFrom);
 rnwCursorSetOriginal=method_getImplementation(class_getInstanceMethod(NSCursor.class,@selector(set)));rnwHook(NSCursor.class,@selector(set),(IMP)rnwCursorSet);
 rnwCursorPushOriginal=method_getImplementation(class_getInstanceMethod(NSCursor.class,@selector(push)));rnwHook(NSCursor.class,@selector(push),(IMP)rnwCursorPush);
 rnwCursorPopOriginal=method_getImplementation(class_getInstanceMethod(NSCursor.class,@selector(pop)));rnwHook(NSCursor.class,@selector(pop),(IMP)rnwCursorPop);
 rnwCursorClassPopOriginal=method_getImplementation(class_getClassMethod(NSCursor.class,@selector(pop)));rnwHook(object_getClass(NSCursor.class),@selector(pop),(IMP)rnwCursorClassPop);
 rnwHook(object_getClass(NSCursor.class),@selector(hide),(IMP)rnwCursorHide);rnwHook(object_getClass(NSCursor.class),@selector(unhide),(IMP)rnwCursorShow);rnwHook(object_getClass(NSCursor.class),@selector(setHiddenUntilMouseMoves:),(IMP)rnwCursorUntilMove);
 rnwMouseOriginal=rnwHook(object_getClass(NSEvent.class),@selector(mouseLocation),(IMP)rnwMouseLocation);rnwWindowMouseOriginal=rnwHook(NSWindow.class,@selector(mouseLocationOutsideOfEventStream),(IMP)rnwWindowMouse);
 rnwEventWindowOriginal=rnwHook(NSEvent.class,@selector(window),(IMP)rnwEventWindow);rnwEventLocationOriginal=rnwHook(NSEvent.class,@selector(locationInWindow),(IMP)rnwEventLocation);rnwDeltaOriginalX=rnwHook(NSEvent.class,@selector(deltaX),(IMP)rnwEventDelta);rnwDeltaOriginalY=rnwHook(NSEvent.class,@selector(deltaY),(IMP)rnwEventDelta);
 [NSNotificationCenter.defaultCenter addObserverForName:NSWindowWillCloseNotification object:nil queue:nil usingBlock:^(NSNotification *n){rnwClosed(rnwRecord(n.object,NO));}];
 for(NSNotificationName name in @[NSWindowDidResizeNotification,NSWindowDidChangeBackingPropertiesNotification])
  [NSNotificationCenter.defaultCenter addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification*n){rnwMain(^{rnwPublish(rnwRecord(n.object,NO));});}];
 NSTimer *maintenance=[NSTimer timerWithTimeInterval:.25 repeats:YES block:^(NSTimer*t){(void)t;for(RNWWindow*r in rnwByID.allValues){if(!r.window)rnwClosed(r);else if(r.visible||r.registered)rnwPublish(r);}}];[NSRunLoop.mainRunLoop addTimer:maintenance forMode:NSRunLoopCommonModes];
 CFRunLoopObserverRef display=CFRunLoopObserverCreateWithHandler(kCFAllocatorDefault,kCFRunLoopBeforeWaiting,true,0,^(CFRunLoopObserverRef observer,CFRunLoopActivity activity){(void)observer;(void)activity;static BOOL updating=NO;if(updating)return;updating=YES;for(RNWWindow*r in rnwByID.allValues)rnwRefreshUI(r,NO);updating=NO;});CFRunLoopAddObserver(CFRunLoopGetMain(),display,kCFRunLoopCommonModes);CFRelease(display);
 dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE,0),^{while(!atomic_load(&rnwStopped)){@autoreleasepool{RHGReply reply={0};rnwSend((RHGWineRequest){.op=RHG_WINE_POLL},&reply);rnwCursorProfileTick();if(reply.eventCount){rnwMain(^{RNWWindow *record=rnwByID[@(reply.frameID)];for(unsigned i=0;i<reply.eventCount&&record.generation==reply.configurationGeneration;i++)rnwDeliver(record,reply.events[i]);rnwPumpEvents();});}usleep(8000);}}});
 rnwActivity=[NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiated|NSActivityLatencyCritical reason:@"Ready hosted foreground game"];
 if(NSApp&&!rnwPolicy(NSApp,@selector(setActivationPolicy:),NSApplicationActivationPolicyProhibited))rnwDeferPolicy();
 fprintf(stderr,"{\"type\":\"native-window-session\",\"stage\":\"connected\",\"frameCopy\":false}\n");
}}
