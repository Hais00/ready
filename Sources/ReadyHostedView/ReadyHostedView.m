// SPDX-License-Identifier: GPL-3.0-only
// The launcher exports its actual drawable storage. No host Metal queue,
// command buffer, encoder, image copy or pixel readback is created here.
#import <os/lock.h>
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#import <IOSurface/IOSurface.h>
#import <servers/bootstrap.h>
#import <bsm/libbsm.h>
#import <libproc.h>
#import <stdatomic.h>
#import <fcntl.h>
#import <unistd.h>
#import <math.h>
#import "ReadyHostedView.h"
#import "ReadyHostedGameProtocol.h"
#import "RHGInputMotion.h"
#import "RHGScrollEvent.h"
#import "RHGWineScene.h"
#import "ReadyCursorImage.h"
#import "RHGStallWatch.h"
#import <dlfcn.h>
#import "../../NativeEmbedding/ReadyPyrowaveDecoder.h"
#define RNP_COMPONENT "host"
#import "../../NativeEmbedding/ReadyNativeProfile.h"
#ifdef RHG_NATIVE_HOST_FIXTURE
#import <mach-o/dyld.h>
extern bool RHGTestSurfacePixel(IOSurfaceRef surface, bool compressed);
#endif

// Only the app's own decoder may consume a renderer packet. The sender
// cannot supply a path, device or destination texture. RHGServe serializes
// all decoding, with no GPU waits in the main-thread presentation callback.
@interface RHGNativeDecoder : NSObject
@property(nonatomic,readonly)unsigned attempts; // Of the last packet.
-(BOOL)decodePacket:(const void *)bytes length:(size_t)size texture:(id<MTLTexture>)texture;
@end
@implementation RHGNativeDecoder {
 void *_library, *_decoder;
 __typeof__(&ReadyPyrowaveDecoderCreate) _create;
 __typeof__(&ReadyPyrowaveDecoderDecodeToTexture) _decode;
 __typeof__(&ReadyPyrowaveDecoderDestroy) _destroy;
}
-(instancetype)init {
 if (!(self=[super init])) return nil;
#ifdef RHG_NATIVE_HOST_FIXTURE
 char path[PATH_MAX],resolved[PATH_MAX];uint32_t length=sizeof(path);
 if(_NSGetExecutablePath(path,&length)||!realpath(path,resolved))return nil;
 NSURL *frameworks=[[[NSURL fileURLWithPath:@(resolved)] URLByDeletingLastPathComponent] URLByAppendingPathComponent:@"Frameworks"];
#else
 NSURL *bundle=NSBundle.mainBundle.bundleURL;
 if(![bundle.pathExtension isEqual:@"app"])return nil;
 NSURL *frameworks=[bundle URLByAppendingPathComponent:@"Contents/Frameworks"];
#endif
 NSURL *file=[frameworks URLByAppendingPathComponent:@"ReadyPyrowave.dylib"];
 if(![file.path isEqual:file.URLByResolvingSymlinksInPath.path])return nil;
 _library=dlopen(file.fileSystemRepresentation,RTLD_NOW|RTLD_LOCAL|RTLD_FIRST);
 if(!_library)return nil;
 _create=dlsym(_library,"ReadyPyrowaveDecoderCreate");
 _decode=dlsym(_library,"ReadyPyrowaveDecoderDecodeToTexture");
 _destroy=dlsym(_library,"ReadyPyrowaveDecoderDestroy");
 return _create&&_decode&&_destroy?self:nil;
}
// When the Mac's GPU restarts, for whatever process, the decode in flight fails
// with it. Refusing the frame would end the game, and the packet is whole and
// still here: decode it again from a clean decoder. Every pass overwrites the
// same texture. The guest holds its frame meanwhile, so give up early.
-(BOOL)decodePacket:(const void *)bytes length:(size_t)size texture:(id<MTLTexture>)texture {
 const uint64_t begun=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
 for(_attempts=1;;_attempts++){
  if(!_decoder)_decoder=_create((__bridge void *)texture.device);
  id<MTLTexture> output=_decoder?(__bridge_transfer id<MTLTexture>)_decode(_decoder,bytes,size,(__bridge void *)texture):nil;
  // The decoder can return its own texture on an incompatible destination.
  // That does not authorize presenting the requested ticket.
  if(output)return output==texture;
  if(_attempts==4||clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-begun>1500*NSEC_PER_MSEC)return NO;
  if(_decoder)_destroy(_decoder);
  _decoder=NULL;
  usleep(20000u<<_attempts);
 }
}
-(void)dealloc {
 if(_decoder)_destroy(_decoder);
 if(_library)dlclose(_library);
}
@end

@interface RHGRenderSlot:NSObject
@property BOOL packetDecoded;
@property uint32_t packetBytes,decodeUS;
@property(nonatomic,strong)id<CAMetalDrawable> drawable;
@property(nonatomic,strong)CAMetalLayer *layer;
@property uint64_t frameID,generation;
@property uint32_t surfaceID;
@end
@implementation RHGRenderSlot @end
@interface RHGAcquireOperation:NSObject {
@public RHGReply response;
}
@property(nonatomic,strong)CAMetalLayer *layer;
@property(nonatomic)uint64_t generation,frameID;
@end
@implementation RHGAcquireOperation
-(void)dealloc{if(response.h.msgh_remote_port)mach_msg_destroy(&response.h);}
@end
@protocol RHGRemoteLayerHosting <NSObject>
@property(nonatomic)uint32_t contextId;
@end
@class RHGHost;
static void RHGCancelPendingAcquire(RHGHost*host);
static void RHGFlushPendingPoll(RHGHost*host,uint64_t serial);
static void RHGStartInputSelfTest(RHGHost*host);
@interface RHGView:NSView
@property(nonatomic,weak)RHGHost *owner;
@end
@interface RHGHost:NSObject {
@public uint8_t nonce[RHG_NONCE_BYTES];
@public _Atomic bool stopped;
@public RHGPointerState pointer;
@public RHGInputQueue inputQueue; // Accessed only on the host main thread.
@public RHGInputQueue resumeInputQueue;
@public os_unfair_lock knownLock; // The four below, for RHGGuess().
@public RHGReply known;
@public uint64_t knownWindow;
@public unsigned ahead;
@public RHGVirtualPointer overlayPointerSnapshot;
@public RHGVirtualPointer overlayPointerResumeSnapshot;
@public RHGPointerSample pointerSample;
@public RHGOverlayTransition overlayTransition;
@public RHGOverlayTransition overlayPriorTransition;
@public _Atomic unsigned diagnosticPending;
/* Long-poll (RHG_POLL_MAY_WAIT): the guest's poll held until input arrives. Main thread. */
@public RHGReply pendingPoll;
@public BOOL pendingPollActive;
@public uint64_t pendingPollSerial;
@public dispatch_source_t inputSelfTest;
}
@property(nonatomic,weak)NSWindow *window;
@property(nonatomic,strong)RHGView *view;
/* Engine surface presentation (RHG_ENGINE_SURFACE_PRESENT): a CAMetalLayer of this window,
 * above the remote layer, that the host itself presents. Created on the first such frame. */
@property(atomic,strong)CAMetalLayer *surfaceLayer;
@property(nonatomic,strong)id<MTLCommandQueue> surfaceQueue;
@property(nonatomic,strong)id<MTLRenderPipelineState> surfacePipeline;
@property(nonatomic,strong)NSMutableDictionary<NSNumber*,id<MTLTexture>> *surfaceTextures;
@property(nonatomic)uint64_t surfaceFrames;
@property(nonatomic,strong)CAMetalLayer *metal;
/* Experimental remote transport owns only a CALayerHost, never producer drawables. */
@property(nonatomic,strong)CALayer<RHGRemoteLayerHosting> *remoteLayer;
@property(nonatomic)BOOL remoteMode;
@property(nonatomic,strong)RHGWineScene *wineScene;
@property(nonatomic)BOOL externalFrameOutput;
@property(nonatomic,assign)void *externalFrameContext;
@property(nonatomic,assign)RHGHostExternalFrameHandoffCallback externalFrameCallback;
@property(nonatomic,strong)dispatch_group_t externalFrameGroup;
@property(nonatomic,strong)NSLock*externalFrameLock;
@property(nonatomic)BOOL externalFrameStopping;
@property(nonatomic,strong)NSCursor *presentedCursor;
@property(nonatomic)CGPoint hardwareCursorPoint;
@property(nonatomic)BOOL hardwareCursorPointValid;
@property(nonatomic)RHGHostWineWindowsChangedCallback wineWindowsChangedCallback;
@property(nonatomic)void*wineWindowsChangedContext;
@property(nonatomic)void *surfaceAvailabilityContext;
@property(nonatomic)RHGHostSurfaceAvailabilityCallback surfaceAvailabilityCallback;
@property(nonatomic)uint32_t wineSurfaceKind;
@property(nonatomic)uint64_t wineActiveWindow;
@property(nonatomic)BOOL remoteTraceEnabled;
@property(nonatomic)unsigned remoteTraceRows;
@property(nonatomic)double remoteTraceLastAt;
@property(nonatomic,copy)NSDictionary *remoteStartupSnapshot;
@property(nonatomic)uint32_t remoteContextID,remoteWidth,remoteHeight,remotePixelFormat;
@property(nonatomic)uint64_t remoteDeviceRegistryID;
@property(nonatomic)BOOL requireMetalDevice,externalMetal;
@property(nonatomic,strong)RHGNativeDecoder *nativeDecoder;
@property(nonatomic)uint64_t nativeDisplayRegistryID,nativeDisplayPresents;
@property(nonatomic,copy)RHGNativeWindowObserver nativeWindowObserver;
@property(nonatomic)uint64_t nativeWindowEpoch;
@property(nonatomic)uint64_t firstTextureRegistryID;
@property(nonatomic,strong)id<MTLDevice> device;
@property(nonatomic,strong)id<CAMetalDrawable> drawable; // Alias only during present/legacy inspection.
@property(nonatomic,strong)NSMutableArray<RHGRenderSlot*> *slots;
@property(nonatomic,strong)RHGAcquireOperation *pendingAcquire;
@property(nonatomic,strong)dispatch_queue_t acquireQueue;
@property(nonatomic,strong)RHGStallWatch *stallWatch;
@property(nonatomic)BOOL acquirePending;
@property(nonatomic)uint32_t pipelineDepth;
@property(nonatomic)uint64_t configurationGeneration;
@property(nonatomic)BOOL renderNegotiated;
@property(nonatomic,copy)NSString *service,*nonceString,*expectedExecutable;
@property(nonatomic)RHGWineLoaderIdentity wineLoaderIdentity;
@property(atomic)mach_port_t port;
@property(atomic)pid_t guestPID;
@property(nonatomic)uint64_t guestBirthSeconds,guestBirthMicroseconds;
@property(nonatomic)uint64_t frameID;
@property(nonatomic)uint32_t surfaceID;
@property(nonatomic)NSUInteger frames,acquires,requests;
@property(nonatomic)BOOL inputTraceEnabled;
@property(nonatomic)uint64_t scrollReceived,scrollPreciseReceived,scrollEligibilityDropped,scrollQueued,scrollDelivered;
@property(nonatomic)BOOL configured,metalHUD,lastFocus,firstFrameAnnounced,firstFrameFromEngine;
@property(nonatomic)BOOL lastInputEligible;
@property(nonatomic,assign)RHGHostOverlayBlurReadyCallback overlayBlurUnavailableCallback;
@property(nonatomic,assign)void*overlayBlurUnavailableContext;
@property(nonatomic,assign)RHGHostFirstFrameCallback firstFrameCallback;
@property(nonatomic,assign)void *firstFrameContext;
@property(nonatomic)int diagnosticFD;
@property(nonatomic,strong)NSLock *diagnosticLock;
@property(nonatomic,strong)dispatch_queue_t diagnosticQueue;
@property(nonatomic)BOOL consoleSessionValid,consoleSessionPending;
@property(nonatomic)double consoleSessionChecked;
@property(nonatomic)uint64_t consoleSessionEpoch;
@property(nonatomic)double began;
@property(nonatomic)BOOL overlayVisible;
@property(nonatomic)BOOL overlayGPUBlurEnabled,overlayBlurReady;
@property(nonatomic)BOOL overlayGPUPrepared;
@property(nonatomic)uint64_t overlayEpoch;
@property(nonatomic)uint64_t overlayTransitionEpoch;
@property(nonatomic)BOOL overlayUIReady,overlayDesiredVisible;
@property(nonatomic)BOOL overlayPointerSnapshotValid;
@property(nonatomic)uint64_t pendingPointerRestoreEpoch;
@property(nonatomic)double pointerInputNotBeforeTime;
@property(nonatomic)unsigned resumeMotionTraceBudget,resumeWarpTraceBudget;
@property(nonatomic,copy)NSDictionary *resumeInputTrace;
@property(nonatomic,assign)RHGHostOverlayBlurReadyCallback overlayBlurReadyCallback;
@property(nonatomic,assign)void *overlayBlurReadyContext;
@property(nonatomic,weak)NSView *overlayBlurPlaceholder;
@property(nonatomic)BOOL pointerEnabled,pointerSuspended,pointerFullscreenSuspended,pointerRetryBlocked,virtualAssociated,virtualInitialized,virtualHiddenUntilMove;
@property(nonatomic)uint32_t virtualHideCount;
@property(nonatomic)double virtualX,virtualY;
@property(nonatomic,strong)NSTimer *pointerTimer;
@property(nonatomic,strong)NSMutableArray *pointerObservers;
-(void)record:(NSString*)phase reason:(NSString*)reason;
-(void)traceRemoteStartup:(NSString*)stage;
-(void)input:(NSEvent*)event type:(uint32_t)type;
-(void)shutdown;
-(BOOL)foregroundEligible;
-(BOOL)foregroundWindowEligible;
-(BOOL)wineActivationEligible;
-(BOOL)windowEligibleAllowingOverlay:(BOOL)allow;
-(BOOL)readConsoleSessionProof;
-(BOOL)consoleSessionAllowed;
-(void)invalidateConsoleSession;
-(void)refreshConsoleSession;
-(void)writeDiagnostic:(NSData*)line;
-(void)reconcilePointer;
-(void)updateGameCursor;
-(void)reconcilePointerWithEligibility:(BOOL)eligible;
-(void)releasePointer;
@end
static BOOL RHGInputBelongsToCurrentGame(RHGHost*host,uint32_t type,double timestamp){
 BOOL pointer=type==RHG_MOUSE_MOVE||type==RHG_MOUSE_DOWN||type==RHG_MOUSE_UP||type==RHG_SCROLL;
 return !pointer||(isfinite(timestamp)&&timestamp>=host.pointerInputNotBeforeTime);
}
static BOOL RHGApplyVirtualPointerInput(RHGHost*host,RHGInput*input){
 BOOL pointer=input->type==RHG_MOUSE_MOVE||input->type==RHG_MOUSE_DOWN||input->type==RHG_MOUSE_UP||input->type==RHG_SCROLL;
 if(!pointer)return YES;
 // An uncaptured physical/Ready coordinate must never become a game position.
 if(!host->pointer.captured)return NO;
 if(input->type==RHG_MOUSE_MOVE){
  RHGVirtualPointer value={host.virtualAssociated,host.virtualInitialized,host.virtualHiddenUntilMove,host.virtualHideCount,host.virtualX,host.virtualY};
  if(host.wineLoaderIdentity.enabled && !host.wineScene)
   RHGAbsoluteMotion(&host->pointerSample,input,value,host.view.bounds.size.width,host.view.bounds.size.height);
  if(!RHGInputPointerMove(&value,input->deltaX,input->deltaY,host.view.bounds.size.width,host.view.bounds.size.height))return NO;
  host.virtualX=value.x;host.virtualY=value.y;host.virtualHiddenUntilMove=value.hiddenUntilMove;
 }
 input->x=host.virtualX;input->y=host.virtualY;return YES;
}
static void RHGTraceResumeInput(RHGHost*host,RHGInput input,NSString*stage,double sourceX,double sourceY,BOOL warp){
 if(!host.inputTraceEnabled)return;
 if(warp){if(!host.resumeWarpTraceBudget)return;host.resumeWarpTraceBudget--;}
 else{if(!host.resumeMotionTraceBudget)return;host.resumeMotionTraceBudget--;}
 host.resumeInputTrace=@{@"eventType":@(input.type),@"timestamp":@(input.timestamp),@"deltaX":@(input.deltaX),@"deltaY":@(input.deltaY),@"sourceX":@(sourceX),@"sourceY":@(sourceY),@"eventX":@(input.x),@"eventY":@(input.y),@"virtualX":@(host.virtualX),@"virtualY":@(host.virtualY),@"associated":@(host.virtualAssociated),@"captured":@(host->pointer.captured),@"restorePending":@(host.pendingPointerRestoreEpoch)};
 [host record:@"input-resume-trace" reason:stage];host.resumeInputTrace=nil;
}
// Retired drawable pools cannot be reused while the authenticated producer may
// still have GPU writes in flight. This path runs only after stop, never per frame.
static BOOL RHGReadPeerBirth(pid_t pid,uint64_t *seconds,uint64_t *microseconds){
 struct proc_bsdinfo info={0};int size=proc_pidinfo(pid,PROC_PIDTBSDINFO,0,&info,sizeof info);
 if(size!=sizeof info||!info.pbi_start_tvsec)return NO;
 *seconds=info.pbi_start_tvsec;*microseconds=info.pbi_start_tvusec;return YES;
}
typedef NS_ENUM(uint32_t,RHGPeerLife){RHGPeerUnknown,RHGPeerSame,RHGPeerGone};
static RHGPeerLife RHGPeerLifeState(pid_t pid,uint64_t seconds,uint64_t microseconds){
 if(pid<=0||!seconds)return RHGPeerUnknown;
 struct proc_bsdinfo info={0};errno=0;int size=proc_pidinfo(pid,PROC_PIDTBSDINFO,0,&info,sizeof info);
 if(size==sizeof info)return info.pbi_start_tvsec==seconds&&info.pbi_start_tvusec==microseconds?RHGPeerSame:RHGPeerGone;
 return errno==ESRCH||errno==ENOENT?RHGPeerGone:RHGPeerUnknown;
}
@interface RHGRetiredRenderPool:NSObject
@property(nonatomic,strong)NSArray<RHGRenderSlot*> *resources;
@property(nonatomic,strong)dispatch_source_t processExit,timer;
@property(nonatomic)pid_t peer;
@property(nonatomic)uint64_t birthSeconds,birthMicroseconds;
@property(nonatomic)BOOL finished;
-(void)finish;
@end
static NSMutableSet<RHGRetiredRenderPool*> *RHGRetiredPools;
static dispatch_queue_t RHGRetirementQueue(void){
 static dispatch_queue_t queue;static dispatch_once_t once;
 dispatch_once(&once,^{queue=dispatch_queue_create("app.ready.hosted.retired-pools",DISPATCH_QUEUE_SERIAL);});return queue;
}
@implementation RHGRetiredRenderPool
-(void)finish{
 if(!NSThread.isMainThread){dispatch_async(dispatch_get_main_queue(),^{[self finish];});return;}
 if(self.finished)return;self.finished=YES;
 if(self.processExit){dispatch_source_cancel(self.processExit);self.processExit=nil;}
 if(self.timer){dispatch_source_cancel(self.timer);self.timer=nil;}
 // The layer is retained by each slot, so releasing retired drawables cannot
 // return their surfaces to any active/new host's pool.
 self.resources=nil;[RHGRetiredPools removeObject:self];
}
@end
static NSUInteger RHGRetiredSlotCount(void){NSUInteger count=0;for(RHGRetiredRenderPool *pool in RHGRetiredPools)count+=pool.resources.count;return count;}
static NSUInteger RHGPendingAcquisitionCount; // Main-owned, including stopped workers until nextDrawable returns.
static BOOL RHGHasRetiredPool(void){return RHGRetiredPools.count>0||RHGPendingAcquisitionCount>0;}
static void RHGRetireRenderSlots(NSArray<RHGRenderSlot*> *slots,pid_t peer,uint64_t seconds,uint64_t microseconds){
 if(!slots.count||RHGPeerLifeState(peer,seconds,microseconds)==RHGPeerGone)return;
 // Normal use has one session. Refuse another host while this bounded pool is
 // awaiting its producer's exit rather than accumulating retained GPU pools.
 if(!RHGRetiredPools)RHGRetiredPools=[NSMutableSet new];
 RHGRetiredRenderPool *pool=[RHGRetiredRenderPool new];pool.resources=[slots copy];pool.peer=peer;pool.birthSeconds=seconds;pool.birthMicroseconds=microseconds;
 [RHGRetiredPools addObject:pool];dispatch_queue_t queue=RHGRetirementQueue();
 if(peer>0){
  pool.processExit=dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC,(uintptr_t)peer,DISPATCH_PROC_EXIT,queue);
  if(pool.processExit){dispatch_source_set_event_handler(pool.processExit,^{[pool finish];});dispatch_resume(pool.processExit);}
 }
 // Covers an exit during registration/PID reuse; unknown errors conservatively
 // retain the pool. Polling exists only for a stopped, outstanding session.
 pool.timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,queue);
 dispatch_source_set_timer(pool.timer,dispatch_time(DISPATCH_TIME_NOW,0),250*NSEC_PER_MSEC,25*NSEC_PER_MSEC);
 dispatch_source_set_event_handler(pool.timer,^{if(RHGPeerLifeState(pool.peer,pool.birthSeconds,pool.birthMicroseconds)==RHGPeerGone)[pool finish];});dispatch_resume(pool.timer);
}

static RHGHost *RHGPointerOwner;
static int32_t RHGAssociate(bool connected,void*context){(void)context;return CGAssociateMouseAndMouseCursorPosition(connected);}
// AppKit must own the hide too: a raw CG hide leaves its cursor bookkeeping
// unaware and gesture dispatch can restore the arrow over the anchored point.
// Exactly one hide/unhide pair belongs to a capture; never show/hide per packet.
static int32_t RHGHide(void*context){(void)context;[NSCursor hide];return kCGErrorSuccess;}
static int32_t RHGShow(void*context){(void)context;[NSCursor unhide];return kCGErrorSuccess;}
static int32_t RHGAnchor(void*context){
 RHGHost*host=(__bridge RHGHost*)context;NSRect rect=[host.window convertRectToScreen:[host.view convertRect:host.view.bounds toView:nil]];
 NSPoint cursor=NSEvent.mouseLocation;
 RHGPointerAnchorPlan plan=RHGPlanPointerAnchor(cursor.x,cursor.y,rect.origin.x,rect.origin.y,rect.size.width,rect.size.height);
 if(!plan.valid)return kCGErrorIllegalArgument;
 // Disassociation already freezes the physical point. Warping an in-window
 // point to the center contaminated the first NSEvent delta after the overlay.
 if(host.inputTraceEnabled)[host record:@"pointer-anchor" reason:plan.warp?@"moved-into-game-window":@"kept-current-position"];
 if(!plan.warp)return kCGErrorSuccess;
 CGPoint point=CGPointMake(plan.x,NSMaxY(NSScreen.screens.firstObject.frame)-plan.y);
 return CGWarpMouseCursorPosition(point);
}
static RHGPointerOps RHGOps(RHGHost*host){return (RHGPointerOps){RHGAssociate,RHGHide,RHGShow,RHGAnchor,(__bridge void*)host};}
/* A game waits in its own thread for some of these: a cursor call goes through Wine's
 * main thread to this one. Say so when this one was busy, at most twice a second. */
static void RHGMainSync(dispatch_block_t block){
 if(NSThread.isMainThread){block();return;}
 static _Atomic uint64_t noted;
 const uint64_t asked=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);__block uint64_t entered=asked;
 dispatch_sync(dispatch_get_main_queue(),^{entered=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);block();});
 const uint64_t done=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);uint64_t last=noted;
 if(done-asked>50000000&&done-last>500000000&&atomic_compare_exchange_strong(&noted,&last,done))
  fprintf(stderr,"READY_HOST main thread busy: a request waited ms=%.1f and took ms=%.1f\n",(double)(entered-asked)/1e6,(double)(done-entered)/1e6);
}
static void RHGNoteBusy(void){
 static uint64_t last,count;const uint64_t now=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);count++; // One thread answers.
 if(now-last>1000000000){fprintf(stderr,"READY_HOST main thread busy: pointer requests answered without it=%llu\n",count);last=now;}
}
static BOOL RHGInputTraceEnabled(void){static BOOL enabled;static dispatch_once_t once;dispatch_once(&once,^{const char*value=getenv("RHG_INPUT_TRACE");enabled=value&&strcmp(value,"1")==0;});return enabled;}
static BOOL RHGRemoteTraceEnabled(void){const char*value=getenv("RHG_REMOTE_TRACE");return value&&strcmp(value,"1")==0;}
static id RHGTraceNumber(double value){return isfinite(value)?@(value):NSNull.null;}
static NSArray*RHGTraceRect(CGRect rect){return @[RHGTraceNumber(rect.origin.x),RHGTraceNumber(rect.origin.y),RHGTraceNumber(rect.size.width),RHGTraceNumber(rect.size.height)];}
static NSDictionary*RHGTraceLayer(CALayer*layer){return @{@"frame":RHGTraceRect(layer.frame),@"bounds":RHGTraceRect(layer.bounds),@"opacity":RHGTraceNumber(layer.opacity),@"hidden":@(layer.hidden),@"masksToBounds":@(layer.masksToBounds),@"contentsScale":RHGTraceNumber(layer.contentsScale)};}
static BOOL RHGFormat(uint32_t format){return format==MTLPixelFormatBGRA8Unorm||format==MTLPixelFormatBGRA8Unorm_sRGB||format==MTLPixelFormatRGBA8Unorm||format==MTLPixelFormatRGBA8Unorm_sRGB||format==MTLPixelFormatRGB10A2Unorm||format==MTLPixelFormatRGBA16Float;}
@implementation RHGView
-(CALayer*)makeBackingLayer{return self.owner.remoteMode?[NSClassFromString(@"CALayerHost") new]:[super makeBackingLayer];}
-(BOOL)acceptsFirstResponder{return YES;}
-(BOOL)isOpaque{return YES;}
-(BOOL)isFlipped{return YES;}
// HostedGamePresentation enables mouseMoved on the window and makes this
// view first responder. A second NSTrackingMouseMoved subscription would
// apply the same physical delta twice, including after closing the overlay.
-(void)keyDown:(NSEvent*)e{[self.owner input:e type:RHG_KEY_DOWN];}
-(void)keyUp:(NSEvent*)e{[self.owner input:e type:RHG_KEY_UP];}
-(void)flagsChanged:(NSEvent*)e{[self.owner input:e type:RHG_FLAGS];}
-(void)mouseMoved:(NSEvent*)e{[self.owner input:e type:RHG_MOUSE_MOVE];}
-(void)mouseDragged:(NSEvent*)e{[self.owner input:e type:RHG_MOUSE_MOVE];}
-(void)rightMouseDragged:(NSEvent*)e{[self.owner input:e type:RHG_MOUSE_MOVE];}
-(void)otherMouseDragged:(NSEvent*)e{[self.owner input:e type:RHG_MOUSE_MOVE];}
-(void)mouseDown:(NSEvent*)e{[self.owner input:e type:RHG_MOUSE_DOWN];}
-(void)mouseUp:(NSEvent*)e{[self.owner input:e type:RHG_MOUSE_UP];}
-(void)rightMouseDown:(NSEvent*)e{[self.owner input:e type:RHG_MOUSE_DOWN];}
-(void)rightMouseUp:(NSEvent*)e{[self.owner input:e type:RHG_MOUSE_UP];}
-(void)otherMouseDown:(NSEvent*)e{[self.owner input:e type:RHG_MOUSE_DOWN];}
-(void)otherMouseUp:(NSEvent*)e{[self.owner input:e type:RHG_MOUSE_UP];}
-(void)scrollWheel:(NSEvent*)e{[self.owner input:e type:RHG_SCROLL];}
@end
@implementation RHGHost
-(instancetype)init{if((self=[super init])){atomic_init(&stopped,false);atomic_init(&diagnosticPending,0);_diagnosticFD=-1;_diagnosticLock=[NSLock new];_diagnosticQueue=dispatch_queue_create("app.ready.hosted.diagnostics",dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,QOS_CLASS_UTILITY,0));_acquireQueue=dispatch_queue_create("app.ready.hosted.acquire",dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,QOS_CLASS_USER_INTERACTIVE,0));_slots=[NSMutableArray new];_pipelineDepth=RHG_MAX_FRAMES_IN_FLIGHT;_configurationGeneration=1;_pointerObservers=[NSMutableArray new];_virtualAssociated=YES;_virtualX=_virtualY=.5;_began=CACurrentMediaTime();_inputTraceEnabled=RHGInputTraceEnabled();_remoteTraceEnabled=RHGRemoteTraceEnabled();}return self;}
-(void)dealloc{[_pointerTimer invalidate];for(NSArray*pair in _pointerObservers)[pair[0]removeObserver:pair[1]];if(_diagnosticFD>=0)close(_diagnosticFD);if(_port)mach_port_destroy(mach_task_self(),_port);}
-(void)record:(NSString*)phase reason:(NSString*)reason{
 if(self.diagnosticFD<0)return;
 if(atomic_fetch_add(&diagnosticPending,1)>=64){atomic_fetch_sub(&diagnosticPending,1);return;}
 NSMutableDictionary*v=[@{@"schema":@1,@"phase":phase,@"elapsedMilliseconds":@((CACurrentMediaTime()-self.began)*1000),@"hostPID":@(getpid()),@"guestPID":@(self.guestPID),@"window":@(self.window.windowNumber),@"frames":@(self.frames),@"acquires":@(self.acquires),@"requests":@(self.requests),@"hostCommandQueues":@0,@"hostCommandBuffers":@0,@"hostEncoders":@0,@"applicationSurfaceCopies":@0,@"pixelReadbacks":@0,@"metalHUDRequested":@(self.metalHUD),@"presentsWithTransaction":@(self.metal.presentsWithTransaction)}mutableCopy];
 if(reason)v[@"reason"]=reason;
 if(self.wineScene)v[@"wineWindows"]=[self.wineScene facts];
 if([phase isEqualToString:@"wine-activation"]){v[@"overlayVisible"]=@(self.overlayVisible);v[@"pointerSuspended"]=@(self.pointerSuspended);v[@"pointerFullscreenSuspended"]=@(self.pointerFullscreenSuspended);v[@"consoleProofValid"]=@(self.consoleSessionValid);v[@"consoleProofAge"]=@(CACurrentMediaTime()-self.consoleSessionChecked);}
 if(self.resumeInputTrace)v[@"input"]=self.resumeInputTrace;
 if([phase hasPrefix:@"overlay-"])v[@"overlayEpoch"]=@(self.overlayEpoch);
 if([phase isEqualToString:@"overlay-transition"]){v[@"transitionStart"]=@(self->overlayTransition.began);v[@"transitionDuration"]=@(self->overlayTransition.duration);v[@"transitionFrom"]=@(self->overlayTransition.from);v[@"transitionTo"]=@(self->overlayTransition.to);}
 if([phase isEqualToString:@"pointer-overlay-restored"]){v[@"overlayEpoch"]=@(self.overlayEpoch);v[@"virtualPointerX"]=@(self.virtualX);v[@"virtualPointerY"]=@(self.virtualY);v[@"virtualAssociated"]=@(self.virtualAssociated);}
 if(self.inputTraceEnabled){v[@"inputTraceEnabled"]=@YES;v[@"scrollReceived"]=@(self.scrollReceived);v[@"scrollPreciseReceived"]=@(self.scrollPreciseReceived);v[@"scrollEligibilityDropped"]=@(self.scrollEligibilityDropped);v[@"scrollQueued"]=@(self.scrollQueued);v[@"scrollDelivered"]=@(self.scrollDelivered);}
 v[@"outstandingFrames"]=@(self.slots.count);v[@"maximumFramesInFlight"]=@(self.pipelineDepth);
 v[@"pendingAcquire"]=@(self.acquirePending);v[@"remoteLayerTransport"]=@(self.remoteMode);
 if(self.remoteContextID&&![phase isEqualToString:@"remote-startup-trace"])v[@"remoteContextID"]=@(self.remoteContextID);
 if([phase isEqualToString:@"remote-startup-trace"]&&self.remoteStartupSnapshot)v[@"startup"]=self.remoteStartupSnapshot;
 if(self.surfaceID)v[@"surfaceID"]=@(self.surfaceID);
 if(self.nativeDecoder)v[@"nativePyrowave"]=@YES;
 if(self.nativeDisplayRegistryID){
  v[@"nativeDisplayRegistryID"]=@(self.nativeDisplayRegistryID);
  v[@"nativeDisplayPresents"]=@(self.nativeDisplayPresents);
 }
 if(self.requireMetalDevice)v[@"requestedMetalRegistryID"]=@(self.remoteDeviceRegistryID);
 if(self.firstTextureRegistryID)v[@"firstTextureRegistryID"]=@(self.firstTextureRegistryID);
 v[@"gameCursorImageAvailable"]=@(self.wineScene.activeCursor!=nil);v[@"hardwareGameCursorShown"]=@(self.presentedCursor!=nil&&self->pointer.captured&&!self->pointer.hidden);
 v[@"pointerEnabled"]=@(self.pointerEnabled);v[@"pointerCaptured"]=@(self->pointer.captured);v[@"pointerCleanupPending"]=@(self->pointer.detached||self->pointer.hidden);
 v[@"pointerError"]=@(self->pointer.error);
 v[@"pointerAnchored"]=@(self->pointer.anchored);
 if([phase hasPrefix:@"pointer-"]){v[@"cursorVisibleReported"]=@(CGCursorIsVisible());v[@"cursorVisibilityQueryDeprecated"]=@YES;}
 NSDictionary *snapshot=[v copy];__weak RHGHost *weak=self;
 dispatch_async(self.diagnosticQueue,^{@autoreleasepool{
  RHGHost *host=weak;if(!host)return;
  @try{NSData*d=[NSJSONSerialization dataWithJSONObject:snapshot options:NSJSONWritingSortedKeys error:nil];if(d){NSMutableData*line=[d mutableCopy];[line appendBytes:"\n" length:1];[host writeDiagnostic:line];}}
  @finally{atomic_fetch_sub(&host->diagnosticPending,1);}
 }});
}
// Opt-in bounded startup diagnostics only. All AppKit/layer reads stay on Main;
// serialization and writes use the existing bounded asynchronous journal.
-(void)traceRemoteStartup:(NSString*)stage{
 if(!self.remoteMode||!self.remoteTraceEnabled||self.diagnosticFD<0||self.firstFrameAnnounced||!self.remoteContextID||atomic_load(&stopped)||self.remoteTraceRows>=8)return;
 double now=CACurrentMediaTime();if(self.remoteTraceRows&&now-self.remoteTraceLastAt<.1)return;
 self.remoteTraceLastAt=now;self.remoteTraceRows++;
 @try{
  NSMutableArray*ancestors=[NSMutableArray new];CALayer*node=self.remoteLayer;
  for(unsigned depth=0;node&&depth<6;depth++,node=node.superlayer)[ancestors addObject:RHGTraceLayer(node)];
  NSMutableArray*subviews=[NSMutableArray new];NSArray<NSView*>*children=self.view.subviews;
  for(NSUInteger i=0;i<MIN((NSUInteger)8,children.count);i++){
   NSView*child=children[i];[subviews addObject:@{@"alphaValue":RHGTraceNumber(child.alphaValue),@"hidden":@(child.hidden),@"hiddenByAncestor":@(child.isHiddenOrHasHiddenAncestor),@"frame":RHGTraceRect(child.frame),@"hasLayer":@(child.layer!=nil),@"layer":child.layer?RHGTraceLayer(child.layer):@{}}];
  }
  pid_t foreground=NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
  self.remoteStartupSnapshot=@{@"row":@(self.remoteTraceRows),@"stage":stage,@"viewWindowMatches":@(self.view.window==self.window),@"windowContentIsView":@(self.window.contentView==self.view),@"viewLayerIsRemoteLayer":@(self.view.layer==self.remoteLayer),@"viewLayerIsCALayerHost":@([self.view.layer isKindOfClass:NSClassFromString(@"CALayerHost")]),@"remoteContextMatches":@(self.remoteLayer.contextId==self.remoteContextID),@"viewAlphaValue":RHGTraceNumber(self.view.alphaValue),@"viewHidden":@(self.view.hidden),@"viewHiddenByAncestor":@(self.view.isHiddenOrHasHiddenAncestor),@"viewFrame":RHGTraceRect(self.view.frame),@"viewBounds":RHGTraceRect(self.view.bounds),@"remoteLayerAncestors":ancestors,@"ancestorChainTruncated":@(node!=nil),@"directSubviews":subviews,@"subviewsTruncated":@(children.count>8),@"windowVisible":@(self.window.visible),@"windowKey":@(self.window.isKeyWindow),@"windowOnActiveSpace":@(self.window.isOnActiveSpace),@"windowOcclusionVisible":@((self.window.occlusionState&NSWindowOcclusionStateVisible)!=0),@"applicationActive":@(NSApp.isActive),@"frontmostIsHost":@(foreground==getpid()),@"frontmostIsAttestedGuest":@(self.guestPID>0&&foreground==self.guestPID)};
  [self record:@"remote-startup-trace" reason:nil];self.remoteStartupSnapshot=nil;
 }@catch(NSException*exception){self.remoteStartupSnapshot=@{@"row":@(self.remoteTraceRows),@"stage":stage,@"exceptionName":exception.name};[self record:@"remote-startup-trace" reason:@"diagnostic-unavailable"];self.remoteStartupSnapshot=nil;}
}
-(void)writeDiagnostic:(NSData*)line{
 [self.diagnosticLock lock];const uint8_t*b=line.bytes;size_t offset=0;
 while(offset<line.length){ssize_t n=write(self.diagnosticFD,b+offset,line.length-offset);if(n<0&&errno==EINTR)continue;if(n<=0)break;offset+=(size_t)n;}
 [self.diagnosticLock unlock];
}
-(BOOL)foregroundWindowEligible {
 return [self windowEligibleAllowingOverlay:NO];
}
-(BOOL)wineActivationEligible{return [self windowEligibleAllowingOverlay:self.wineScene.liveOverlaySupported];}
-(BOOL)windowEligibleAllowingOverlay:(BOOL)allow {
 if(self.nativeDisplayRegistryID&&!self.nativeDisplayPresents)return NO;
 if(self.wineScene&&!self.wineScene.hasSurface)return NO;
 if(atomic_load(&stopped)||(!allow&&(self.overlayVisible||self.pointerSuspended||self.pointerFullscreenSuspended))||!self.window||self.view.window!=self.window||self.view.isHiddenOrHasHiddenAncestor||!NSApp.isActive||NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier!=getpid()||(!allow&&!self.window.isKeyWindow)||!self.window.isOnActiveSpace||self.window.isMiniaturized||!(self.window.occlusionState&NSWindowOcclusionStateVisible))return NO;
 if(self.guestPID>0){char path[PROC_PIDPATHINFO_MAXSIZE]={0};if(proc_pidpath(self.guestPID,path,sizeof path)<=0||!RHGMatchesExecutable(path,self.expectedExecutable.fileSystemRepresentation,self.wineLoaderIdentity))return NO;}
 return YES;
}
-(BOOL)readConsoleSessionProof {
 CFDictionaryRef session=CGSessionCopyCurrentDictionary();if(!session)return NO;
 CFTypeRef console=CFDictionaryGetValue(session,kCGSessionOnConsoleKey),login=CFDictionaryGetValue(session,kCGSessionLoginDoneKey),user=CFDictionaryGetValue(session,kCGSessionUserIDKey);
 int32_t uid=-1;BOOL valid=console==kCFBooleanTrue&&login==kCFBooleanTrue&&user&&CFGetTypeID(user)==CFNumberGetTypeID()&&CFNumberGetValue(user,kCFNumberSInt32Type,&uid)&&uid==(int32_t)getuid();CFRelease(session);return valid;
}
-(BOOL)consoleSessionAllowed {
 double age=CACurrentMediaTime()-self.consoleSessionChecked;
 return self.consoleSessionValid&&age>=0&&age<=.35;
}
-(void)invalidateConsoleSession {self.consoleSessionEpoch++;self.consoleSessionValid=NO;self.consoleSessionChecked=0;}
-(void)refreshConsoleSession {
 if(atomic_load(&stopped)||self.consoleSessionPending)return;
 self.consoleSessionPending=YES;uint64_t epoch=self.consoleSessionEpoch;__weak RHGHost *weak=self;
 static dispatch_queue_t audits;static dispatch_once_t once;
 dispatch_once(&once,^{audits=dispatch_queue_create("app.ready.hosted.console-audit",dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,QOS_CLASS_UTILITY,0));});
 dispatch_async(audits,^{@autoreleasepool{
  RHGHost *host=weak;if(!host)return;BOOL valid=[host readConsoleSessionProof];double checked=CACurrentMediaTime();
  dispatch_async(dispatch_get_main_queue(),^{RHGHost *current=weak;if(!current)return;current.consoleSessionPending=NO;
   if(atomic_load(&current->stopped))return;
   if(current.consoleSessionEpoch!=epoch){[current refreshConsoleSession];return;}
   current.consoleSessionValid=valid;current.consoleSessionChecked=checked;[current reconcilePointer];
  });
 }});
}
-(BOOL)foregroundEligible {
 return [self foregroundWindowEligible]&&[self consoleSessionAllowed];
}
-(void)releasePointer {
 BOOL owned=self->pointer.detached||self->pointer.hidden;
 if(self.presentedCursor){self.presentedCursor=nil;[self.window invalidateCursorRectsForView:self.view];[NSCursor.arrowCursor set];}self.hardwareCursorPointValid=NO;int32_t previousError=self->pointer.error;
 RHGPointerRelease(&self->pointer,RHGOps(self));
 if(owned&&(!self->pointer.error||previousError!=self->pointer.error))[self record:self->pointer.error?@"pointer-release-failed":@"pointer-released" reason:nil];
 if(!self->pointer.detached&&!self->pointer.hidden&&RHGPointerOwner==self)RHGPointerOwner=nil;
 if(atomic_load(&stopped)&&!self->pointer.detached&&!self->pointer.hidden){[self.pointerTimer invalidate];self.pointerTimer=nil;}
}
-(void)updateGameCursor {
 // A game cursor must never expose or reposition the physical desktop cursor.
 // Sprite pixels are retained per window for in-frame rendering, independently
 // of Ready's exclusive, hidden physical-pointer lease.
 if(self->pointer.captured&&!self->pointer.hidden){[NSCursor hide];self->pointer.hidden=true;}
 self.presentedCursor=nil;self.hardwareCursorPointValid=NO;
}
-(void)reconcilePointer {
 [self reconcilePointerWithEligibility:self.pointerEnabled&&self.firstFrameAnnounced&&[self foregroundEligible]];
}
-(void)reconcilePointerWithEligibility:(BOOL)eligible {
 BOOL allowed=self.pointerEnabled&&self.firstFrameAnnounced&&eligible&&(!self.wineScene||(self.wineScene.hasSurface&&!self.wineScene.bitmapActive));
 if(!allowed){self.pointerRetryBlocked=NO;[self releasePointer];return;}
 if(self.pointerRetryBlocked){if(self->pointer.detached||self->pointer.hidden)[self releasePointer];return;}
 if(RHGPointerOwner&&RHGPointerOwner!=self){[RHGPointerOwner releasePointer];if(RHGPointerOwner)return;}
 if(!self.virtualInitialized){NSPoint p=[self.view convertPoint:self.window.mouseLocationOutsideOfEventStream fromView:nil];self.virtualX=fmax(0,fmin(1,p.x/fmax(1,self.view.bounds.size.width)));self.virtualY=fmax(0,fmin(1,p.y/fmax(1,self.view.bounds.size.height)));self.virtualInitialized=YES;}
 BOOL was=self->pointer.captured;RHGPointerReconcile(&self->pointer,RHGOps(self),true);
 if(self->pointer.detached||self->pointer.hidden)RHGPointerOwner=self;
 [self updateGameCursor];
 if(!was&&self->pointer.captured){
  NSPoint p=[self.view convertPoint:self.window.mouseLocationOutsideOfEventStream fromView:nil];
  NSSize size=self.view.bounds.size;
  self->pointerSample=(RHGPointerSample){p.x/fmax(1,size.width),p.y/fmax(1,size.height),YES};
  [self record:@"pointer-captured" reason:nil];
 }else if(!was&&self->pointer.error){self.pointerRetryBlocked=YES;[self record:@"pointer-capture-failed" reason:nil];}
}
-(void)input:(NSEvent*)e type:(uint32_t)type{
 BOOL traceWheel=self.inputTraceEnabled&&type==RHG_SCROLL;
 if(traceWheel){self.scrollReceived++;if(e.hasPreciseScrollingDeltas)self.scrollPreciseReceived++;}
 BOOL eligible=[self foregroundEligible];[self reconcilePointerWithEligibility:eligible];
 if(!RHGInputBelongsToCurrentGame(self,type,e.timestamp)){
  if(type==RHG_MOUSE_MOVE)RHGTraceResumeInput(self,(RHGInput){.type=type,.timestamp=e.timestamp,.deltaX=e.deltaX,.deltaY=e.deltaY},@"discarded-before-resume",0,0,NO);return;
 }
 if(!self.firstFrameAnnounced||!eligible){if(traceWheel){self.scrollEligibilityDropped++;if(self.scrollReceived==1||self.scrollReceived%32==0)[self record:@"input-scroll" reason:@"eligibility-dropped"];}return;}RHGInput input={0};input.type=type;input.modifiers=e.modifierFlags;input.timestamp=e.timestamp;
 if(type==RHG_KEY_DOWN||type==RHG_KEY_UP||type==RHG_FLAGS){input.keyCode=e.keyCode;input.repeat=type==RHG_KEY_DOWN&&e.isARepeat;NSData*text=[((type==RHG_FLAGS?@"":e.charactersIgnoringModifiers)?:@"")dataUsingEncoding:NSUTF8StringEncoding];input.charactersLength=(uint32_t)MIN(sizeof input.characters,text.length);if(input.charactersLength)memcpy(input.characters,text.bytes,input.charactersLength);}
 else{NSPoint p=[self.view convertPoint:e.locationInWindow fromView:nil];input.x=self.view.bounds.size.width>0?p.x/self.view.bounds.size.width:0;input.y=self.view.bounds.size.height>0?p.y/self.view.bounds.size.height:0;
  // AppKit raises for clickCount on a genuine NSScrollWheel event. Read only
  // fields applicable to this event kind; scroll deltas are captured below.
  if(type==RHG_MOUSE_DOWN||type==RHG_MOUSE_UP){input.button=(uint32_t)e.buttonNumber;input.clickCount=(uint32_t)MAX(0,e.clickCount);}
  else if(type==RHG_MOUSE_MOVE){input.deltaX=e.deltaX;input.deltaY=e.deltaY;
   if(e.type==NSEventTypeRightMouseDragged)input.button=1;
   else if(e.type==NSEventTypeOtherMouseDragged){CGEventRef raw=e.CGEvent;input.button=raw?(uint32_t)CGEventGetIntegerValueField(raw,kCGMouseEventButtonNumber):2;}
  }
 }
 if(type==RHG_SCROLL && !RHGCaptureScrollEvent(e,&input)){[self record:@"input-rejected" reason:@"invalid-scroll-input"];return;}
 double sourceX=input.x,sourceY=input.y;
 if(self.pendingPointerRestoreEpoch){
  if(!RHGInputQueuePush(&self->resumeInputQueue,input)){[self record:@"input-rejected" reason:@"resume-input-queue-overflow"];[self shutdown];}
  if(type==RHG_MOUSE_MOVE)RHGTraceResumeInput(self,input,@"held",sourceX,sourceY,NO);return;
 }
 if((!self.wineScene||!self.wineScene.bitmapActive)&&!RHGApplyVirtualPointerInput(self,&input))return;
 [self updateGameCursor];
 if(type==RHG_MOUSE_MOVE)RHGTraceResumeInput(self,input,@"delivered",sourceX,sourceY,NO);
 if(!RHGInputQueuePush(&self->inputQueue,input)){
  // A bounded queue must not silently lose a release and leave held controls.
  [self record:@"input-rejected" reason:@"input-control-queue-overflow"];[self shutdown];
 }else{
  if(traceWheel){self.scrollQueued++;if(self.scrollReceived==1||self.scrollReceived%32==0)[self record:@"input-scroll" reason:@"queued"];}
  // A poll the guest left waiting takes this input now (RHG_POLL_MAY_WAIT).
  if(self->pendingPollActive)RHGFlushPendingPoll(self,0);
 }
 // Capture was reconciled before delivery. A post-scroll show/hide repair
 // itself exposes the cursor and accumulates run-loop work during a gesture.
}
-(void)shutdown{
 [self.externalFrameLock lock];if(atomic_load(&stopped)){[self.externalFrameLock unlock];return;}self.externalFrameStopping=YES;atomic_store(&stopped,true);[self.externalFrameLock unlock];
 if(self.stallWatch)atomic_store(&self.stallWatch->stopped,true);
 [self.wineScene stop];self.wineScene=nil;
 RHGCancelPendingAcquire(self);
 if(self.remoteMode){self.remoteLayer.contextId=0;self.remoteContextID=0;}
 self.pointerEnabled=NO;[self releasePointer];
 for(id pair in self.pointerObservers){[[pair objectAtIndex:0]removeObserver:[pair objectAtIndex:1]];}[self.pointerObservers removeAllObjects];
 self.firstFrameCallback=NULL;self.firstFrameContext=NULL;
 self.nativeWindowObserver=nil;self.nativeWindowEpoch++;
 if(self->inputSelfTest){dispatch_source_cancel(self->inputSelfTest);self->inputSelfTest=nil;}
 if(self->pendingPollActive)RHGFlushPendingPoll(self,0);
 [self record:@"stopped" reason:nil];
 mach_port_t port=self.port;self.port=MACH_PORT_NULL;if(port)mach_port_destroy(mach_task_self(),port);
 NSArray<RHGRenderSlot*> *retired=[self.slots copy];[self.slots removeAllObjects];if(self.stallWatch)atomic_store(&self.stallWatch->held,0);
 RHGRetireRenderSlots(retired,self.guestPID,self.guestBirthSeconds,self.guestBirthMicroseconds);
 self.drawable=nil;self.metal.developerHUDProperties=@{@"mode":@"disabled"};
 CAMetalLayer *surfaceLayer=self.surfaceLayer;self.surfaceLayer=nil;
 if(surfaceLayer)RHGMainSync(^{[CATransaction begin];[CATransaction setDisableActions:YES];[surfaceLayer removeFromSuperlayer];[CATransaction commit];});
}
@end
static BOOL RHGQueuePointerSync(RHGHost*host){
 RHGInput input={0};input.type=RHG_MOUSE_MOVE;input.x=host.virtualX;input.y=host.virtualY;input.timestamp=CACurrentMediaTime();
 if(RHGInputQueuePush(&host->inputQueue,input))return YES;
 [host record:@"input-rejected" reason:@"pointer-sync-queue-overflow"];[host shutdown];return NO;
}
static void RHGFill(RHGHost*host,RHGReply*reply){
 // Rendering does not revalidate physical pointer ownership. Input/POLL,
 // enabled changes, notifications and the independent timer do so freshly.
 BOOL focus=NO,inputEligible=NO,stableWineFocus=host.wineScene.inputGateSupported;
 if(reply->op==RHG_POLL){inputEligible=[host foregroundEligible];focus=stableWineFocus?[host wineActivationEligible]:inputEligible;[host reconcilePointerWithEligibility:inputEligible];}
 reply->framesInFlight=host.pipelineDepth;reply->configurationGeneration=host.configurationGeneration;
 reply->magic=RHG_MAGIC;reply->version=RHG_VERSION;reply->window=(uint32_t)host.window.windowNumber;
 if(host.remoteMode){reply->width=host.remoteWidth;reply->height=host.remoteHeight;reply->pixelFormat=host.remotePixelFormat;reply->deviceRegistryID=host.remoteDeviceRegistryID;}
 else{reply->width=(uint32_t)host.metal.drawableSize.width;reply->height=(uint32_t)host.metal.drawableSize.height;reply->pixelFormat=(uint32_t)host.metal.pixelFormat;reply->deviceRegistryID=host.device.registryID;}reply->backingScale=host.window.backingScaleFactor;
 reply->pointerCaptured=host->pointer.captured;reply->pointerAssociated=host.virtualAssociated;reply->pointerHideCount=host.virtualHideCount;reply->pointerHiddenUntilMove=host.virtualHiddenUntilMove;reply->pointerError=host->pointer.error;
 reply->logicalWidth=host.view.bounds.size.width;reply->logicalHeight=host.view.bounds.size.height;
 reply->pointerX=host.virtualX;reply->pointerY=host.virtualY;
 NSRect screenRect=[host.window convertRectToScreen:[host.view convertRect:host.view.bounds toView:nil]];
 reply->quartzOriginX=screenRect.origin.x;reply->quartzOriginY=NSMaxY(NSScreen.screens.firstObject.frame)-NSMaxY(screenRect);reply->cocoaOriginX=screenRect.origin.x;reply->cocoaOriginY=screenRect.origin.y;
 if(reply->op==RHG_POLL)[host traceRemoteStartup:@"poll"];
 if(reply->op!=RHG_POLL||reply->eventCount)return;
 if(focus!=host.lastFocus){if(host.wineScene)[host record:@"wine-activation" reason:focus?@"foreground-entered":@"foreground-left"];RHGInput change={0};change.type=RHG_FOCUS;change.keyCode=focus?1:0;change.timestamp=CACurrentMediaTime();if(!focus){RHGInputQueueClear(&host->inputQueue);RHGInputQueueClear(&host->resumeInputQueue);}
  if(focus&&host.pendingPointerRestoreEpoch==host.overlayEpoch&&host.pendingPointerRestoreEpoch){change.button=1;change.modifiers=host.pendingPointerRestoreEpoch;}
  if(!RHGInputQueuePush(&host->inputQueue,change)){[host record:@"input-rejected" reason:@"input-control-queue-overflow"];[host shutdown];}
  else if(focus)RHGQueuePointerSync(host);
  host.lastFocus=focus;}
 else if(stableWineFocus&&focus&&host.lastInputEligible&&!inputEligible){
  RHGInput release={.type=RHG_FOCUS,.keyCode=2,.timestamp=CACurrentMediaTime()};
  if(!RHGInputQueuePush(&host->inputQueue,release)){[host shutdown];return;}
 }
 else if(host.wineScene.liveOverlaySupported&&focus&&!host.lastInputEligible&&inputEligible){
  RHGInput resume={.type=RHG_FOCUS,.keyCode=3,.timestamp=CACurrentMediaTime()};
  if(!RHGInputQueuePush(&host->inputQueue,resume)){[host shutdown];return;}
 }
 host.lastInputEligible=inputEligible;
 reply->eventCount=RHGInputQueuePop(&host->inputQueue,reply->events,RHG_MAX_EVENTS);
 if(host.inputTraceEnabled){uint64_t previous=host.scrollDelivered;for(unsigned i=0;i<reply->eventCount;i++)if(reply->events[i].type==RHG_SCROLL)host.scrollDelivered++;if(host.scrollDelivered!=previous&&(previous==0||previous/32!=host.scrollDelivered/32))[host record:@"input-scroll" reason:@"poll-delivered"];}
}
static void RHGConfigureLayer(RHGHost*host,const RHGRequest*q,RHGReply*reply){
 uint64_t pixels=(uint64_t)q->width*q->height;
 if(host.slots.count||host.drawable||host.acquirePending){reply->status=RHG_BUSY;return;}
 if(q->configurationGeneration!=host.configurationGeneration){reply->status=RHG_REJECTED;return;}
 if(!q->width||!q->height||q->width>8192||q->height>8192||pixels>33554432||!RHGFormat(q->pixelFormat)||q->deviceRegistryID!=host.device.registryID||q->displaySyncEnabled>1){reply->status=RHG_UNSUPPORTED;return;}
 BOOL sync=q->displaySyncEnabled!=0;
 if(host.configured&&host.metal.pixelFormat==q->pixelFormat&&host.metal.drawableSize.width==q->width&&host.metal.drawableSize.height==q->height&&host.metal.displaySyncEnabled==sync){reply->displaySyncEnabled=host.metal.displaySyncEnabled?1:0;return;}
 if(host.configurationGeneration==UINT64_MAX){reply->status=RHG_UNSUPPORTED;return;}host.configurationGeneration++;
 host.metal.pixelFormat=(MTLPixelFormat)q->pixelFormat;host.metal.drawableSize=CGSizeMake(q->width,q->height);host.metal.displaySyncEnabled=sync;host.configured=YES;
 RHGFill(host,reply);reply->displaySyncEnabled=host.metal.displaySyncEnabled?1:0;[host record:@"configured" reason:nil];
}
/* Remote layer metadata is bounded independently of native CA buffering. The
 * context ID is accepted only after this server's nonce/executable/UID/PID-birth
 * attestation; it is not treated as authority to create arbitrary host windows. */
static BOOL RHGRemoteMetadataValid(RHGHost*host,const RHGRequest*q){
 if(q->remoteTextureFlags&~(RHG_REMOTE_TEXTURE_SHADER_READABLE|RHG_REMOTE_TEXTURE_FRAMEBUFFER_ONLY))return NO;
 if(q->op!=RHG_REMOTE_FIRST_FRAME&&q->remoteTextureFlags)return NO;
 if((q->remoteTextureFlags&(RHG_REMOTE_TEXTURE_SHADER_READABLE|RHG_REMOTE_TEXTURE_FRAMEBUFFER_ONLY))==(RHG_REMOTE_TEXTURE_SHADER_READABLE|RHG_REMOTE_TEXTURE_FRAMEBUFFER_ONLY))return NO;
 if((q->width==0)!=(q->height==0))return NO;
 if(q->width&&(q->width>8192||q->height>8192||(uint64_t)q->width*q->height>33554432))return NO;
 if(q->pixelFormat&&!RHGFormat(q->pixelFormat))return NO;
 if(q->deviceRegistryID&&q->deviceRegistryID!=host.remoteDeviceRegistryID)return NO;
 return YES;
}
static void RHGAdoptRemoteMetadata(RHGHost*host,const RHGRequest*q){
 if(q->width){host.remoteWidth=q->width;host.remoteHeight=q->height;}
 if(q->pixelFormat)host.remotePixelFormat=q->pixelFormat;
}
static BOOL RHGRemoteGeometry(RHGHost*host,BOOL initial){
 CGFloat scale=host.window.backingScaleFactor;NSSize logical=initial?host.window.screen.frame.size:host.view.bounds.size;
 double width=ceil(logical.width*scale),height=ceil(logical.height*scale);
 if(!isfinite(width)||!isfinite(height)||!isfinite(scale)||scale<=0||width<1||height<1||width>8192||height>8192||width*height>33554432)return NO;
 host.remoteWidth=(uint32_t)width;host.remoteHeight=(uint32_t)height;
 // remoteLayer is the NSView backing layer. Its frame is in its parent's
 // coordinates (including flipped ancestors), not view.bounds coordinates.
 // AppKit owns placement and resizing; overriding it moves a child host to0,0.
 host.remoteLayer.contentsScale=scale;return YES;
}
static void RHGSendReply(RHGHost*host,RHGReply*reply){
 if(!reply->h.msgh_remote_port)return;
 kern_return_t sent=mach_msg(&reply->h,MACH_SEND_MSG|MACH_SEND_TIMEOUT,reply->h.msgh_size,0,MACH_PORT_NULL,2000,MACH_PORT_NULL);
 if(sent!=KERN_SUCCESS){
  // The failed message still owns its destination send-once right and any
  // exported surface descriptor. Destroy both, including non-complex replies.
  mach_msg_destroy(&reply->h);
  dispatch_async(dispatch_get_main_queue(),^{[host record:@"peer-lost" reason:nil];[host shutdown];});
 }
 reply->h.msgh_remote_port=MACH_PORT_NULL;
}
static void RHGCancelPendingAcquire(RHGHost*host){
 RHGAcquireOperation*operation=host.pendingAcquire;if(!operation||!operation->response.h.msgh_remote_port)return;
 RHGReply stopped=operation->response;operation->response.h.msgh_remote_port=MACH_PORT_NULL;stopped.status=RHG_STOPPED;
 // Cancellation must not sit behind the blocked acquisition worker.
 dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE,0),^{RHGReply reply=stopped;RHGSendReply(host,&reply);});
}
static BOOL RHGAcquireAsync(RHGHost*host,const RHGRequest*q,RHGReply*reply){
 if(!host.configured){reply->status=RHG_UNSUPPORTED;return NO;}
 if(q->configurationGeneration!=host.configurationGeneration){reply->status=RHG_REJECTED;return NO;}
 if(host.acquirePending||host.slots.count>=host.pipelineDepth){reply->status=RHG_BUSY;return NO;}
 if(host.frameID==UINT64_MAX){reply->status=RHG_UNSUPPORTED;return NO;}
 if(!reply->h.msgh_remote_port){reply->status=RHG_REJECTED;return NO;}
 RHGAcquireOperation*operation=[RHGAcquireOperation new];operation.layer=host.metal;operation.generation=host.configurationGeneration;operation.frameID=host.frameID;
 operation->response=*reply;reply->h.msgh_remote_port=MACH_PORT_NULL;
 host.pendingAcquire=operation;host.acquirePending=YES;RHGPendingAcquisitionCount++;
 dispatch_async(host.acquireQueue,^{@autoreleasepool{
  id<CAMetalDrawable>drawable=nil;mach_port_t surfacePort=MACH_PORT_NULL;uint32_t surfaceID=0,status=RHG_OK;
  @try{
   const uint64_t acquireNS=RNPNow();
   RHGStallAcquireBegin(host.stallWatch);
   drawable=[operation.layer nextDrawable];
   RHGStallAcquireEnd(host.stallWatch);
   RNPRecord(2,acquireNS,RNPNow(),operation.frameID,drawable!=nil,0,0);
   IOSurfaceRef surface=drawable.texture.iosurface;
   if(!surface)status=RHG_UNSUPPORTED;
   else{surfaceID=IOSurfaceGetID(surface);if(!surfaceID)status=RHG_REJECTED;
    else{surfacePort=IOSurfaceCreateMachPort(surface);if(!surfacePort)status=RHG_UNSUPPORTED;}}
  }@catch(NSException*exception){(void)exception;status=RHG_UNSUPPORTED;RHGStallAcquireEnd(host.stallWatch);}
  __block RHGReply completed={0};__block mach_port_t ownedSurface=surfacePort;
  RHGMainSync(^{
   BOOL current=host.pendingAcquire==operation;
   if(current){host.pendingAcquire=nil;host.acquirePending=NO;}
   if(RHGPendingAcquisitionCount)RHGPendingAcquisitionCount--;
   completed=operation->response;operation->response.h.msgh_remote_port=MACH_PORT_NULL;
   if(!completed.h.msgh_remote_port)return; // Stop already consumed the one reply right.
   if(atomic_load(&host->stopped)){completed.status=RHG_STOPPED;return;}
   if(!current||host.configurationGeneration!=operation.generation||host.metal!=operation.layer||host.frameID!=operation.frameID){completed.status=RHG_REJECTED;return;}
   if(status!=RHG_OK){completed.status=status;[host record:@"rejected" reason:@"drawable-acquisition-unavailable"];return;}
   if(host.slots.count>=host.pipelineDepth){completed.status=RHG_BUSY;return;}
   for(RHGRenderSlot*held in host.slots)if(held.surfaceID==surfaceID){completed.status=RHG_REJECTED;return;}
   RHGRenderSlot*slot=[RHGRenderSlot new];slot.drawable=drawable;slot.layer=operation.layer;slot.surfaceID=surfaceID;slot.frameID=host.frameID++;slot.generation=operation.generation;
   [host.slots addObject:slot];host.surfaceID=slot.surfaceID;host.acquires++;
   if(host.stallWatch)atomic_store(&host.stallWatch->held,(unsigned)host.slots.count);
   RHGStallDone(host.stallWatch,RHG_ACQUIRE);
   RHGFill(host,&completed);completed.frameID=slot.frameID;completed.surfaceID=slot.surfaceID;completed.configurationGeneration=slot.generation;
   completed.h.msgh_bits|=MACH_MSGH_BITS_COMPLEX;completed.body.msgh_descriptor_count=1;
   completed.port=(mach_msg_port_descriptor_t){.name=ownedSurface,.disposition=MACH_MSG_TYPE_MOVE_SEND,.type=MACH_MSG_PORT_DESCRIPTOR};ownedSurface=MACH_PORT_NULL;
  });
  if(ownedSurface)mach_port_deallocate(mach_task_self(),ownedSurface);
  RHGSendReply(host,&completed);
 }});
 return YES;
}
static BOOL RHGOverlayBlurReadyAllowed(RHGHost*host,const RHGRequest*q){
 return host.remoteMode&&host.overlayVisible&&host.overlayGPUBlurEnabled&&host.firstFrameAnnounced
  &&host.remoteContextID&&q->surfaceID==host.remoteContextID&&q->frameID==host.overlayEpoch&&host.overlayEpoch;
}
static BOOL RHGStartOverlayTransition(RHGHost*host,BOOL visible){
 if(!host.overlayVisible||!host.overlayGPUBlurEnabled||!host.firstFrameAnnounced)return NO;
 if(visible&&(!host.overlayGPUPrepared||!host.overlayUIReady||!host.overlayDesiredVisible))return NO;
 if(visible&&host.overlayTransitionEpoch==host.overlayEpoch&&host->overlayTransition.to==1)return NO;
 if(!visible||(host.overlayTransitionEpoch==host.overlayEpoch&&host->overlayTransition.to==0)){
  if(host.overlayEpoch==UINT64_MAX){[host shutdown];return NO;}host.overlayEpoch++;
 }
 host.overlayDesiredVisible=visible;
 double now=CACurrentMediaTime(),start=now+RHG_OVERLAY_TRANSITION_LEAD_SECONDS;
 RHGOverlayTransition previous=now<host->overlayTransition.began?host->overlayPriorTransition:host->overlayTransition;
 double from=RHGOverlayTransitionValue(previous,start);host->overlayPriorTransition=previous;
 host->overlayTransition=(RHGOverlayTransition){from,visible?1:0,start,RHG_OVERLAY_TRANSITION_SECONDS};host.overlayTransitionEpoch=host.overlayEpoch;
 RHGInput animation={0};animation.type=RHG_OVERLAY_ANIMATE;animation.modifiers=host.overlayEpoch;animation.keyCode=visible?1:0;animation.timestamp=start;animation.x=from;animation.deltaX=RHG_OVERLAY_TRANSITION_SECONDS;
 if(!RHGInputQueuePush(&host->inputQueue,animation)){[host shutdown];return NO;}
 [host.overlayBlurPlaceholder removeFromSuperview];host.overlayBlurPlaceholder=nil;
 if(host.overlayBlurReadyCallback)host.overlayBlurReadyCallback(host.overlayBlurReadyContext);
 [host record:@"overlay-transition" reason:visible?@"opening":@"closing"];return YES;
}
static BOOL RHGVirtualPointerPolicyAllowed(RHGHost*host){
 // Virtual bookkeeping never grants physical capture. Do not reject a menu's
 // one-shot association change solely because the async console proof aged.
 return host.overlayVisible||[host foregroundWindowEligible];
}
static BOOL RHGRestoreOverlayPointer(RHGHost*host,const RHGRequest*q){
 if(host.overlayVisible||!host.pendingPointerRestoreEpoch||q->frameID!=host.pendingPointerRestoreEpoch||q->frameID!=host.overlayEpoch)return NO;
 RHGVirtualPointer saved=host->overlayPointerResumeSnapshot;
 host.virtualX=saved.x;host.virtualY=saved.y;host.virtualInitialized=saved.initialized;
 // Association belongs to the game's current menu/camera mode. Replaying the
 // pre-overlay mode here could integrate the first delta twice or freeze it.
 host.pendingPointerRestoreEpoch=0;RHGQueuePointerSync(host);
 RHGInput inputs[RHG_INPUT_QUEUE_CAPACITY];uint32_t count=RHGInputQueuePop(&host->resumeInputQueue,inputs,RHG_INPUT_QUEUE_CAPACITY);
 for(uint32_t i=0;i<count;i++){
  double x=inputs[i].x,y=inputs[i].y;
  if(RHGApplyVirtualPointerInput(host,&inputs[i])){
   if(inputs[i].type==RHG_MOUSE_MOVE)RHGTraceResumeInput(host,inputs[i],@"replayed",x,y,NO);
   if(!RHGInputQueuePush(&host->inputQueue,inputs[i])){[host shutdown];return NO;}
  }
 }
 [host updateGameCursor];[host record:@"pointer-overlay-restored" reason:@"after-game-focus-callbacks"];return YES;
}
static BOOL RHGWineFrameRequestShapeValid(const RHGWineFrameRequest*q){
 return q&&q->h.msgh_size==sizeof(*q)&&(q->h.msgh_bits&MACH_MSGH_BITS_COMPLEX)&&
  q->body.msgh_descriptor_count==1&&q->port.type==MACH_MSG_PORT_DESCRIPTOR&&
  q->port.name!=MACH_PORT_NULL&&q->port.disposition==MACH_MSG_TYPE_PORT_SEND&&
  q->op==RHG_WINE_FRAME_HANDOFF&&q->sessionVersion==RHG_WINE_SESSION_VERSION&&
  q->reserved==0&&q->colorSpaceName[sizeof(q->colorSpaceName)-1]==0;
}

/* RHG_ENGINE_SURFACE_PRESENT (see ReadyHostedGameProtocol.h). Runs on the service thread:
 * draws the guest's IOSurface into the host's own CAMetalLayer, presents it, waits for the
 * GPU to finish reading the surface, then replies with the latest on-screen frame. */
static _Atomic uint64_t RHGSurfaceShownFrame,RHGSurfaceShownNs;
static void RHGSurfacePresent(RHGHost*host,RHGSurfacePresentRequest*q){
 RHGReply reply={0};
 reply.h.msgh_remote_port=q->h.msgh_remote_port;reply.h.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE,0);reply.h.msgh_size=sizeof reply;
 reply.op=RHG_ENGINE_SURFACE_PRESENT;reply.requestID=q->requestID;reply.magic=RHG_MAGIC;reply.version=RHG_VERSION;reply.status=RHG_REJECTED;
 BOOL shape=q->body.msgh_descriptor_count==1&&q->port.type==MACH_MSG_PORT_DESCRIPTOR&&q->port.name!=MACH_PORT_NULL&&
  q->port.disposition==MACH_MSG_TYPE_PORT_SEND;
 if(!shape){mach_msg_destroy(&q->h);return;}
 mach_msg_audit_trailer_t*t=(void*)((uint8_t*)q+round_msg(q->h.msgh_size));
 BOOL auth=q->magic==RHG_MAGIC&&q->version==RHG_VERSION&&t->msgh_trailer_type==MACH_MSG_TRAILER_FORMAT_0&&
  t->msgh_trailer_size>=sizeof(*t)&&audit_token_to_euid(t->msgh_audit)==geteuid()&&
  timingsafe_bcmp(q->nonce,host->nonce,RHG_NONCE_BYTES)==0&&host.guestPID>0&&audit_token_to_pid(t->msgh_audit)==host.guestPID&&
  host.remoteMode&&host.firstFrameAnnounced&&!atomic_load(&host->stopped);
 IOSurfaceRef surface=auth?IOSurfaceLookupFromMachPort(q->port.name):NULL;
 mach_port_deallocate(mach_task_self(),q->port.name);q->port.name=MACH_PORT_NULL;
 BOOL valid=surface&&IOSurfaceGetPlaneCount(surface)==0&&IOSurfaceGetBytesPerElement(surface)==4&&
  IOSurfaceGetPixelFormat(surface)==(OSType)'BGRA'&&IOSurfaceGetWidth(surface)==q->width&&IOSurfaceGetHeight(surface)==q->height&&
  q->width>0&&q->height>0&&q->width<=8192&&q->height<=8192;
 if(valid&&!host.surfaceLayer){
  RHGMainSync(^{
   if(host.surfaceLayer||!host.view.layer||atomic_load(&host->stopped))return;
   id<MTLDevice> device=host.device?:MTLCreateSystemDefaultDevice();
   NSError*error=nil;
   NSString*source=@"#include <metal_stdlib>\n using namespace metal;\n struct V { float4 p [[position]]; float2 uv; };\n"
    "vertex V rhg_surface_vertex(uint id [[vertex_id]]) { float2 uv = float2((id << 1) & 2, id & 2); V v;"
    " v.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); v.uv = uv; return v; }\n"
    "fragment float4 rhg_surface_fragment(V in [[stage_in]], texture2d<float> t [[texture(0)]]) {"
    " constexpr sampler s(filter::linear, address::clamp_to_edge); return t.sample(s, in.uv); }\n";
   id<MTLLibrary> library=[device newLibraryWithSource:source options:nil error:&error];
   MTLRenderPipelineDescriptor*description=[MTLRenderPipelineDescriptor new];
   description.vertexFunction=[library newFunctionWithName:@"rhg_surface_vertex"];
   description.fragmentFunction=[library newFunctionWithName:@"rhg_surface_fragment"];
   description.colorAttachments[0].pixelFormat=MTLPixelFormatBGRA8Unorm;
   id<MTLRenderPipelineState> pipeline=description.vertexFunction?[device newRenderPipelineStateWithDescriptor:description error:&error]:nil;
   if(!pipeline){[host record:@"engine-surface-layer" reason:@"pipeline-failed"];return;}
   CAMetalLayer*layer=[CAMetalLayer layer];
   layer.device=device;layer.pixelFormat=MTLPixelFormatBGRA8Unorm;layer.framebufferOnly=YES;layer.opaque=YES;
   CGFloat scale=host.window.backingScaleFactor>0?host.window.backingScaleFactor:2;
   layer.contentsScale=scale;layer.frame=host.view.layer.bounds;layer.anchorPoint=CGPointZero;layer.position=CGPointZero;
   layer.autoresizingMask=kCALayerWidthSizable|kCALayerHeightSizable;layer.zPosition=1;
   layer.drawableSize=CGSizeMake(layer.bounds.size.width*scale,layer.bounds.size.height*scale);
   [CATransaction begin];[CATransaction setDisableActions:YES];[host.view.layer addSublayer:layer];[CATransaction commit];
   host.surfaceQueue=[device newCommandQueue];host.surfacePipeline=pipeline;host.surfaceTextures=[NSMutableDictionary new];
   host.surfaceLayer=layer;[host record:@"engine-surface-layer" reason:nil];
  });
 }
 CAMetalLayer*layer=host.surfaceLayer;
 if(valid&&layer&&!atomic_load(&host->stopped)){@autoreleasepool{
  const CGFloat scale=layer.contentsScale>0?layer.contentsScale:2;
  const CGSize want=CGSizeMake(round(layer.bounds.size.width*scale),round(layer.bounds.size.height*scale));
  if(want.width>=1&&want.height>=1&&!CGSizeEqualToSize(layer.drawableSize,want))layer.drawableSize=want;
  const BOOL sync=(q->flags&RHG_SURFACE_FLAG_DISPLAY_SYNC)!=0;
  if(layer.displaySyncEnabled!=sync)layer.displaySyncEnabled=sync;
  NSNumber*key=@(IOSurfaceGetID(surface));id<MTLTexture> texture=host.surfaceTextures[key];
  if(!texture||texture.width!=q->width||texture.height!=q->height){
   if(host.surfaceTextures.count>=8)[host.surfaceTextures removeAllObjects];
   MTLTextureDescriptor*d=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:q->width height:q->height mipmapped:NO];
   d.usage=MTLTextureUsageShaderRead;d.storageMode=MTLStorageModeShared;
   texture=[layer.device newTextureWithDescriptor:d iosurface:surface plane:0];
   if(texture)host.surfaceTextures[key]=texture;
  }
  id<CAMetalDrawable> drawable=texture?[layer nextDrawable]:nil;
  if(drawable){
   id<MTLCommandBuffer> commands=[host.surfaceQueue commandBuffer];
   MTLRenderPassDescriptor*pass=[MTLRenderPassDescriptor renderPassDescriptor];
   pass.colorAttachments[0].texture=drawable.texture;pass.colorAttachments[0].loadAction=MTLLoadActionDontCare;pass.colorAttachments[0].storeAction=MTLStoreActionStore;
   id<MTLRenderCommandEncoder> encoder=[commands renderCommandEncoderWithDescriptor:pass];
   [encoder setRenderPipelineState:host.surfacePipeline];[encoder setFragmentTexture:texture atIndex:0];
   [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];[encoder endEncoding];
   const uint64_t frame=q->frameID;
   [drawable addPresentedHandler:^(id<MTLDrawable> shown){
    const CFTimeInterval at=shown.presentedTime;
    if(at>0&&isfinite(at)){atomic_store(&RHGSurfaceShownNs,(uint64_t)(at*1e9));atomic_store(&RHGSurfaceShownFrame,frame);}
   }];
   [commands presentDrawable:drawable];[commands commit];[commands waitUntilCompleted];
   host.surfaceFrames++;
   reply.status=RHG_OK;
  }else reply.status=RHG_BUSY;
 }}
 reply.frameID=atomic_load(&RHGSurfaceShownFrame);reply.configurationGeneration=atomic_load(&RHGSurfaceShownNs);
 if(surface)CFRelease(surface);
 RHGSendReply(host,&reply);
}

/* Long-poll and its self-test. READY_INPUT_PUSH=0 in Ready answers every poll at once (old
 * behaviour); the guest decides whether to ask (RHG_POLL_MAY_WAIT). */
static BOOL RHGLongPollEnabled(void){static int on=-1;if(on<0){const char*v=getenv("READY_INPUT_PUSH");on=!(v&&!strcmp(v,"0"));}return on;}
#define RHG_LONG_POLL_MS 6
static void RHGFlushPendingPoll(RHGHost*host,uint64_t serial){
 if(!host->pendingPollActive||(serial&&serial!=host->pendingPollSerial))return;
 RHGReply reply=host->pendingPoll;host->pendingPollActive=NO;
 if(atomic_load(&host->stopped))reply.status=RHG_STOPPED;else RHGFill(host,&reply);
 RHGSendReply(host,&reply);
}
/* READY_INPUT_SELFTEST=<ms>: a zero-delta mouse move stamped with the current time every <ms>
 * once the first frame is shown, so the guest can measure input delivery without a person. */
static void RHGStartInputSelfTest(RHGHost*host){
 const char*v=getenv("READY_INPUT_SELFTEST");const double ms=v?atof(v):0;
 if(ms<1||ms>1000||host->inputSelfTest)return;
 dispatch_source_t timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_main_queue());
 __weak RHGHost*weakHost=host;
 dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,(int64_t)(ms*1e6)),(uint64_t)(ms*1e6),(uint64_t)(ms*1e5));
 dispatch_source_set_event_handler(timer,^{
  RHGHost*h=weakHost;if(!h||atomic_load(&h->stopped))return;
  RHGInput input={0};input.type=RHG_MOUSE_MOVE;input.x=h.virtualX;input.y=h.virtualY;input.timestamp=CACurrentMediaTime();
  if(RHGInputQueuePush(&h->inputQueue,input)&&h->pendingPollActive)RHGFlushPendingPoll(h,0);
 });
 host->inputSelfTest=timer;dispatch_resume(timer);
 [host record:@"input-self-test" reason:nil];
}
static BOOL RHGPointerRequest(uint32_t op){return (op>=RHG_POINTER_ASSOCIATE&&op<=RHG_POINTER_CURSOR)||op==RHG_WINE_POINTER||op==RHG_WINE_CURSOR_IMAGE;}
/* A game calls for its cursor from its render thread, often every frame, and waits. The answer is
 * bookkeeping that follows from the last one, so it does not wait for a launcher that builds a page:
 * the main thread applies the same request later, in the same order. Under knownLock. */
static BOOL RHGGuess(RHGHost*host,const RHGRequest*q,RHGReply*reply){
 const RHGWineRequest*wine=(const void*)q;const BOOL window=q->op>=RHG_WINE_HELLO;
 if(host->known.status!=RHG_OK||!host->known.window||host->knownWindow!=(window?wine->windowID:0))return NO;
 RHGReply next=host->known;next.eventCount=0;next.pointerError=0;
 if(q->op!=RHG_WINE_CURSOR_IMAGE){
  RHGVirtualPointer v={next.pointerAssociated,true,next.pointerHiddenUntilMove,next.pointerHideCount,next.pointerX,next.pointerY};
  if(RHGVirtualPointerRequest(&v,window?wine->kind:q->op,window?wine->flags:q->pointerAction,window?wine->x:q->pointerX,window?wine->y:q->pointerY,true))return NO;
  next.pointerAssociated=v.associated;next.pointerHiddenUntilMove=v.hiddenUntilMove;next.pointerHideCount=v.hideCount;next.pointerX=v.x;next.pointerY=v.y;
 }
 host->known=next;host->ahead++;
 next.h=reply->h;next.op=reply->op;next.requestID=reply->requestID;*reply=next;return YES;
}
static void RHGReceiveNativePacket(RHGHost *host,RHGNativePyrowaveRequest *q){
 const uint64_t receivedNS=RNPNow();
 if(q->body.msgh_descriptor_count!=1||q->packet.type!=MACH_MSG_OOL_DESCRIPTOR||
    MACH_MSGH_BITS_REMOTE(q->h.msgh_bits)!=MACH_MSG_TYPE_PORT_SEND_ONCE){
  mach_msg_destroy(&q->h);return;
 }
 __block RHGReply reply={0};
 reply.h.msgh_remote_port=q->h.msgh_remote_port;q->h.msgh_remote_port=MACH_PORT_NULL;
 reply.h.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE,0);reply.h.msgh_size=sizeof reply;
 reply.magic=RHG_MAGIC;reply.version=RHG_VERSION;reply.op=q->op;reply.requestID=q->requestID;reply.status=RHG_REJECTED;
 mach_msg_audit_trailer_t *trailer=(void*)((uint8_t*)q+round_msg(q->h.msgh_size));
 pid_t pid=host.guestPID;
 BOOL valid=q->magic==RHG_MAGIC&&q->version==RHG_VERSION&&!q->flags&&q->requestID&&
  q->packet.address&&q->packet.size>=8&&q->packet.size<=RHG_NATIVE_PYROWAVE_MAX_BYTES&&!(q->packet.size%4)&&
  q->width>=128&&q->height>=128&&q->width<=8192&&q->height<=8192&&(uint64_t)q->width*q->height<=33554432&&
  q->pixelFormat==MTLPixelFormatBGRA8Unorm&&trailer->msgh_trailer_type==MACH_MSG_TRAILER_FORMAT_0&&
  trailer->msgh_trailer_size>=sizeof(*trailer)&&audit_token_to_euid(trailer->msgh_audit)==geteuid()&&
  pid>0&&pid==audit_token_to_pid(trailer->msgh_audit)&&timingsafe_bcmp(q->nonce,host->nonce,RHG_NONCE_BYTES)==0&&
  RHGPeerLifeState(pid,host.guestBirthSeconds,host.guestBirthMicroseconds)==RHGPeerSame;
 __block RHGRenderSlot *slot=nil;
 if(valid){
  uint32_t geometry;memcpy(&geometry,q->packet.address,sizeof geometry);
  valid=((geometry&0x3fff)+1==q->width)&&(((geometry>>14)&0x3fff)+1==q->height);
 }
 if(valid)RHGMainSync(^{
  if(!host.nativeDecoder||!host.renderNegotiated||atomic_load(&host->stopped)||
     q->configurationGeneration!=host.configurationGeneration)return;
  for(RHGRenderSlot *one in host.slots){
   if(one.frameID!=q->frameID||one.surfaceID!=q->surfaceID||one.generation!=q->configurationGeneration||one.packetDecoded)continue;
   id<MTLTexture> texture=one.drawable.texture;
   if(texture.width==q->width&&texture.height==q->height&&texture.pixelFormat==q->pixelFormat&&
      texture.device.registryID==host.device.registryID&&!texture.framebufferOnly)slot=one;
   break;
  }
 });
 const uint64_t decodeStart=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
 const BOOL decoded=slot&&[host.nativeDecoder decodePacket:q->packet.address length:q->packet.size texture:slot.drawable.texture];
 if(!decoded||host.nativeDecoder.attempts>1){
  // A refusal ends the game: leave the reason in the session's log.
  NSString*reason=!valid?@"invalid-request":!slot?@"no-matching-slot":decoded?@"decoded-after-retry":@"decode-failed";
  dispatch_async(dispatch_get_main_queue(),^{[host record:@"native-packet" reason:reason];});
 }
 if(decoded){
  const uint64_t decodedNS=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  const uint64_t decodeUS=(decodedNS-decodeStart)/1000;
  // Record only validated, successfully decoded packets. The start of this
  // record is the receive timestamp, before validation and decoding.
  RNPRecord(1,receivedNS,decodedNS,q->frameID,q->packet.size,decodeStart,host.pipelineDepth);
  RHGStallDone(host.stallWatch,RHG_STALL_DECODED);
  RHGMainSync(^{
   if(atomic_load(&host->stopped)||![host.slots containsObject:slot]||host.configurationGeneration!=slot.generation)return;
   slot.packetDecoded=YES;
   slot.packetBytes=q->packet.size;
   slot.decodeUS=decodeUS<=UINT32_MAX?(uint32_t)decodeUS:0;
   RHGFill(host,&reply);reply.status=RHG_OK;reply.frameID=slot.frameID;reply.surfaceID=slot.surfaceID;
   RHGStallDone(host.stallWatch,RHG_NATIVE_PYROWAVE_FRAME);
  });
 }
 // Destroy the received virtual copy on every path. The send-once reply
 // right above belongs to RHGSendReply, not to this message any longer.
 mach_msg_destroy(&q->h);
 RHGSendReply(host,&reply);
}
static void RHGServe(RHGHost*host){
 NSMutableData*receiveBuffer=[NSMutableData dataWithLength:sizeof(RHGCursorImageRequest)+RHG_CURSOR_MAX_BYTES+sizeof(mach_msg_max_trailer_t)];
 while(!atomic_load(&host->stopped)){@autoreleasepool{
  RHGRequest*incoming=receiveBuffer.mutableBytes;mach_port_t port=host.port;if(!port)break;
  mach_msg_option_t options=MACH_RCV_MSG|MACH_RCV_TIMEOUT|MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0)|MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);
  kern_return_t result=mach_msg(&incoming->h,options,0,(mach_msg_size_t)receiveBuffer.length,port,50,MACH_PORT_NULL);
  if(result==MACH_RCV_TIMED_OUT)continue;if(result!=KERN_SUCCESS)break;
  if((incoming->h.msgh_bits&MACH_MSGH_BITS_COMPLEX)&&incoming->h.msgh_size==sizeof(RHGNativePyrowaveRequest)&&
     ((RHGNativePyrowaveRequest*)(void*)incoming)->op==RHG_NATIVE_PYROWAVE_FRAME){
   RHGReceiveNativePacket(host,(void*)incoming);continue;
  }
  /* Frame messages are the only accepted complex Wine messages. Their
   * descriptor transfers one local IOSurface right; it is never forwarded to
   * Linux. The registered sink must synchronously copy bytes to owned bounded
   * storage before ACCEPTED so the producer can safely recycle its slot. */
  if((incoming->h.msgh_bits&MACH_MSGH_BITS_COMPLEX)&&incoming->h.msgh_size==sizeof(RHGSurfacePresentRequest)&&
     ((RHGSurfacePresentRequest*)(void*)incoming)->op==RHG_ENGINE_SURFACE_PRESENT){
   RHGSurfacePresent(host,(void*)incoming);continue;
  }
  if(incoming->h.msgh_bits&MACH_MSGH_BITS_COMPLEX){
   RHGWineFrameRequest*frame=(void*)incoming;__block RHGReply frameReply={0};
   frameReply.h.msgh_remote_port=frame->h.msgh_remote_port;frameReply.h.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE,0);frameReply.h.msgh_size=sizeof frameReply;
   frameReply.op=RHG_WINE_FRAME_HANDOFF;frameReply.requestID=frame->requestID;frameReply.magic=RHG_MAGIC;frameReply.version=RHG_VERSION;
   if(!RHGWineFrameRequestShapeValid(frame)){mach_msg_destroy(&frame->h);continue;}
   mach_msg_audit_trailer_t*frameTrailer=(void*)((uint8_t*)frame+round_msg(frame->h.msgh_size));
   BOOL frameAuth=frame->magic==RHG_MAGIC&&frame->version==RHG_VERSION&&frameTrailer->msgh_trailer_type==MACH_MSG_TRAILER_FORMAT_0&&frameTrailer->msgh_trailer_size>=sizeof(*frameTrailer)&&audit_token_to_euid(frameTrailer->msgh_audit)==geteuid()&&timingsafe_bcmp(frame->nonce,host->nonce,RHG_NONCE_BYTES)==0;
   pid_t framePID=frameAuth?audit_token_to_pid(frameTrailer->msgh_audit):0;
   IOSurfaceRef surface=frameAuth?IOSurfaceLookupFromMachPort(frame->port.name):NULL;
   /* IOSurfaceLookupFromMachPort does not consume the received send right. */
   mach_port_deallocate(mach_task_self(),frame->port.name);frame->port.name=MACH_PORT_NULL;
   const uint64_t requiredSurfaceBytes=(uint64_t)frame->bytesPerRow*frame->height;
   BOOL surfaceValid=surface&&frame->bytesPerRow&&frame->height&&IOSurfaceGetPlaneCount(surface)==0&&
    IOSurfaceGetBytesPerElement(surface)==4&&IOSurfaceGetWidth(surface)==frame->width&&IOSurfaceGetHeight(surface)==frame->height&&
    IOSurfaceGetBytesPerRow(surface)==frame->bytesPerRow&&IOSurfaceGetAllocSize(surface)>=requiredSurfaceBytes&&IOSurfaceGetAllocSize(surface)<=64u*1024u*1024u&&
    ((frame->pixelFormat==RHG_FRAME_FORMAT_BGRA8&&IOSurfaceGetPixelFormat(surface)==(OSType)'BGRA')||
     (frame->pixelFormat==RHG_FRAME_FORMAT_RGBA8&&IOSurfaceGetPixelFormat(surface)==(OSType)'RGBA'));
   __block BOOL identityValid=NO,duplicateFrame=NO;BOOL receiverReady=NO;
   [host.externalFrameLock lock];receiverReady=host.externalFrameOutput&&!host.externalFrameStopping&&host.externalFrameCallback!=NULL;[host.externalFrameLock unlock];
   if(frameAuth&&surfaceValid&&receiverReady&&!atomic_load(&host->stopped)){
    RHGMainSync(^{
     identityValid=host.wineScene&&[host.wineScene validateExternalFrameRequest:frame pid:framePID auditVersion:(uint32_t)audit_token_to_pidversion(frameTrailer->msgh_audit)];
     duplicateFrame=identityValid&&[host.wineScene externalFrameRequestWasAccepted:frame pid:framePID];
    });
   }
   uint32_t sinkResult=RHG_EXTERNAL_FRAME_STOP;
   if(identityValid&&duplicateFrame)frameReply.status=RHG_OK;
   else if(identityValid){
    RHGExternalFrameMetadata metadata={.pid=framePID,.processVersion=(uint32_t)audit_token_to_pidversion(frameTrailer->msgh_audit),.contextID=frame->contextID,.width=frame->width,.height=frame->height,.pixelFormat=frame->pixelFormat,.flags=frame->flags,.bytesPerRow=frame->bytesPerRow,.windowID=frame->windowID,.generation=frame->generation,.frameID=frame->frameID,.sourceDeviceRegistryID=frame->deviceRegistryID};
    memcpy(metadata.colorSpaceName,frame->colorSpaceName,sizeof metadata.colorSpaceName);
    RHGHostExternalFrameHandoffCallback callback=NULL;void*callbackContext=NULL;
    [host.externalFrameLock lock];if(!host.externalFrameStopping){callback=host.externalFrameCallback;callbackContext=host.externalFrameContext;if(callback)dispatch_group_enter(host.externalFrameGroup);}[host.externalFrameLock unlock];
    if(callback){@try { sinkResult=callback(callbackContext,(void *)surface,&metadata); }
     @catch(NSException*exception){(void)exception;sinkResult=RHG_EXTERNAL_FRAME_STOP;}
     dispatch_group_leave(host.externalFrameGroup);}
    if(sinkResult==RHG_EXTERNAL_FRAME_ACCEPTED){
     __block BOOL committed=NO;RHGMainSync(^{committed=[host.wineScene commitExternalFrameRequest:frame pid:framePID];});
     frameReply.status=committed?RHG_OK:RHG_REJECTED;
    }else if(sinkResult==RHG_EXTERNAL_FRAME_RETRY)frameReply.status=RHG_BUSY;
    else frameReply.status=RHG_UNSUPPORTED;
   }else frameReply.status=RHG_REJECTED;
   const uint32_t frameStatus=frameReply.status;
   RHGMainSync(^{RHGFill(host,&frameReply);frameReply.status=frameStatus;frameReply.op=RHG_WINE_FRAME_HANDOFF;frameReply.requestID=frame->requestID;frameReply.frameID=frame->frameID;frameReply.width=frame->width;frameReply.height=frame->height;frameReply.pixelFormat=frame->pixelFormat;frameReply.deviceRegistryID=frame->deviceRegistryID;frameReply.logicalWidth=frame->width;frameReply.logicalHeight=frame->height;});
   if(surface)CFRelease(surface);
   RHGSendReply(host,&frameReply);continue;
  }
  // The main thread may read the message after the next one has arrived here.
  NSData*kept=[NSData dataWithBytes:incoming length:MIN((NSUInteger)incoming->h.msgh_size,receiveBuffer.length)];
  const RHGRequest*q=kept.bytes;__block RHGReply reply={0};__block BOOL deferred=NO;dispatch_block_t work=nil;
  reply.h.msgh_remote_port=q->h.msgh_remote_port;reply.h.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE,0);reply.h.msgh_size=sizeof reply;reply.op=q->op;reply.requestID=q->requestID;
  BOOL wineRequest=q->op>=RHG_WINE_HELLO&&q->op<=RHG_WINE_CURSOR_IMAGE;
  BOOL cursorRequest=q->op==RHG_WINE_CURSOR_IMAGE;
  if((cursorRequest?!RHGCursorImageValid((const void*)q,q->h.msgh_size):q->h.msgh_size!=(wineRequest?(q->op==RHG_WINE_WINDOW_TITLE?sizeof(RHGWineTitleRequest):sizeof(RHGWineRequest)):sizeof(RHGRequest)))||(q->h.msgh_bits&MACH_MSGH_BITS_COMPLEX)){mach_msg_destroy(&incoming->h);continue;}
  mach_msg_audit_trailer_t*t=(void*)((uint8_t*)incoming+round_msg(incoming->h.msgh_size));
  BOOL valid=q->magic==RHG_MAGIC&&q->version==RHG_VERSION&&t->msgh_trailer_type==MACH_MSG_TRAILER_FORMAT_0&&t->msgh_trailer_size>=sizeof(*t)&&audit_token_to_euid(t->msgh_audit)==geteuid()&&timingsafe_bcmp(q->nonce,host->nonce,RHG_NONCE_BYTES)==0;
  pid_t pid=valid?audit_token_to_pid(t->msgh_audit):0;const uint32_t auditVersion=(uint32_t)audit_token_to_pidversion(t->msgh_audit);
  if(wineRequest){
   if(!valid||!host.wineScene){reply.status=RHG_REJECTED;reply.magic=RHG_MAGIC;reply.version=RHG_VERSION;}
   else work=^{[kept self];
    host.requests++;
    /* Drain existing overlay/focus controls through the same bounded queue,
     * then let the scene route them to the correct live window/peer. */
    reply.op=RHG_POLL;RHGFill(host,&reply);reply.op=q->op;
    for(unsigned i=0;i<reply.eventCount;i++)if(![host.wineScene input:reply.events[i]]){[host shutdown];break;}
    reply.eventCount=0;
    const RHGWineRequest*wine=(const void*)q;
    BOOL activePointer=q->op==RHG_WINE_POINTER&&pid==host.wineScene.activePID&&wine->windowID==host.wineScene.activeWindow;
    if(activePointer)[host.wineScene storePointer:(RHGVirtualPointer){host.virtualAssociated,host.virtualInitialized,host.virtualHiddenUntilMove,host.virtualHideCount,host.virtualX,host.virtualY} pid:pid window:wine->windowID];
    reply.status=atomic_load(&host->stopped)?RHG_STOPPED:[host.wineScene handle:(const RHGWineRequest*)q pid:pid auditVersion:auditVersion reply:&reply];
    if(reply.status==RHG_OK&&q->op>=RHG_WINE_BLUR_PREPARED&&q->op<=RHG_WINE_BLUR_UNAVAILABLE){
     RHGRequest blur={.surfaceID=wine->contextID,.frameID=wine->ownerID};
     if(!RHGOverlayBlurReadyAllowed(host,&blur))reply.status=RHG_REJECTED;
     else if(q->op==RHG_WINE_BLUR_UNAVAILABLE){host.overlayGPUBlurEnabled=NO;if(host.overlayBlurUnavailableCallback)host.overlayBlurUnavailableCallback(host.overlayBlurUnavailableContext);}
     else {if(q->op==RHG_WINE_BLUR_PREPARED)host.overlayGPUPrepared=YES;else host.overlayBlurReady=YES;RHGStartOverlayTransition(host,YES);}
    }
    if(reply.status==RHG_OK&&cursorRequest){[host updateGameCursor];[host record:@"pointer-cursor-image" reason:@"owned-hardware-cursor"]; }
    if(reply.status==RHG_OK&&activePointer){
     RHGVirtualPointer value=[host.wineScene pointerForPID:pid window:wine->windowID];BOOL associationChanged=host.virtualAssociated!=value.associated;
     if(associationChanged||wine->kind==RHG_POINTER_WARP)RHGInputQueueBarrier(&host->inputQueue);
     host.virtualAssociated=value.associated;host.virtualInitialized=value.initialized;host.virtualHiddenUntilMove=value.hiddenUntilMove;host.virtualHideCount=value.hideCount;host.virtualX=value.x;host.virtualY=value.y;
     if(associationChanged&&value.associated&&!host.overlayVisible&&!host.pendingPointerRestoreEpoch)RHGQueuePointerSync(host);
     [host reconcilePointer];reply.pointerCaptured=host->pointer.captured;
    }
    if(q->op==RHG_WINE_HELLO&&reply.status==RHG_OK)host.renderNegotiated=YES;
   };
  }
  if(!wineRequest&&valid&&host.guestPID==0){char path[PROC_PIDPATHINFO_MAXSIZE]={0};valid=q->op==RHG_HELLO&&q->reserved==(host.remoteMode?RHG_TRANSPORT_REMOTE_LAYER:RHG_TRANSPORT_SURFACE)&&(host.remoteMode?q->framesInFlight==0:(q->framesInFlight>=1&&q->framesInFlight<=RHG_MAX_FRAMES_IN_FLIGHT))&&proc_pidpath(pid,path,sizeof path)>0&&host.expectedExecutable.length&&RHGMatchesExecutable(path,host.expectedExecutable.fileSystemRepresentation,host.wineLoaderIdentity);if(valid){uint64_t seconds=0,microseconds=0;valid=RHGReadPeerBirth(pid,&seconds,&microseconds);if(valid){host.guestBirthSeconds=seconds;host.guestBirthMicroseconds=microseconds;host.guestPID=pid;if(host.stallWatch)atomic_store(&host.stallWatch->running,true);}}}
  if(!wineRequest)valid=valid&&pid>0&&host.guestPID==pid;
  if(!wineRequest&&valid&&(q->op==RHG_REMOTE_ATTACH||q->op==RHG_REMOTE_FIRST_FRAME||q->op==RHG_REMOTE_BLUR_READY||q->op==RHG_REMOTE_BLUR_PREPARED)){
   char path[PROC_PIDPATHINFO_MAXSIZE]={0};valid=host.remoteMode&&RHGPeerLifeState(pid,host.guestBirthSeconds,host.guestBirthMicroseconds)==RHGPeerSame&&proc_pidpath(pid,path,sizeof path)>0&&RHGMatchesExecutable(path,host.expectedExecutable.fileSystemRepresentation,host.wineLoaderIdentity);
  }
  if(wineRequest){}
  else if(!valid){reply.status=RHG_REJECTED;reply.magic=RHG_MAGIC;reply.version=RHG_VERSION;}
  else work=^{[kept self];
   host.requests++;RHGFill(host,&reply);
   if(atomic_load(&host->stopped)){reply.status=RHG_STOPPED;return;}
   if(q->op==RHG_HELLO){
    if(q->reserved!=(host.remoteMode?RHG_TRANSPORT_REMOTE_LAYER:RHG_TRANSPORT_SURFACE)){reply.status=RHG_REJECTED;return;}
    if(host.remoteMode){if(q->framesInFlight!=0){reply.status=RHG_REJECTED;return;}host.pipelineDepth=0;host.renderNegotiated=YES;reply.framesInFlight=0;[host record:@"guest-connected" reason:@"remote-layer"];return;}
    if(q->framesInFlight<1||q->framesInFlight>RHG_MAX_FRAMES_IN_FLIGHT||(host.renderNegotiated&&q->framesInFlight!=host.pipelineDepth)){reply.status=RHG_REJECTED;return;}
    host.pipelineDepth=q->framesInFlight;host.renderNegotiated=YES;reply.framesInFlight=host.pipelineDepth;[host record:@"guest-connected" reason:nil];
   }else if(!host.renderNegotiated){reply.status=RHG_REJECTED;return;}
   else if(q->op==RHG_POLL){
    if(q->reserved==RHG_POLL_MAY_WAIT&&!reply.eventCount&&!host->pendingPollActive&&RHGLongPollEnabled()){
     host->pendingPoll=reply;host->pendingPollActive=YES;deferred=YES;const uint64_t serial=++host->pendingPollSerial;
     dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)RHG_LONG_POLL_MS*NSEC_PER_MSEC),dispatch_get_main_queue(),^{RHGFlushPendingPoll(host,serial);});
    }
   }
   else if((host.remoteMode||host.nativeDisplayRegistryID)&&
           (q->op==RHG_CONFIGURE||q->op==RHG_ACQUIRE||q->op==RHG_PRESENT)){reply.status=RHG_UNSUPPORTED;return;}
   else if(q->op==RHG_NATIVE_DISPLAY_PRESENT){
    if(!host.nativeDisplayRegistryID||host.nativeDisplayRegistryID!=q->deviceRegistryID||
       host.nativeDisplayPresents==UINT64_MAX||q->frameID!=host.nativeDisplayPresents+1||
       q->surfaceID||!q->width||!q->height||q->width>8192||q->height>8192||
       (uint64_t)q->width*q->height>33554432||q->pixelFormat!=MTLPixelFormatBGRA8Unorm||
       !isfinite(q->gpuSeconds)||q->gpuSeconds<0||q->reserved||q->remoteTextureFlags){
     reply.status=RHG_REJECTED;return;
    }
    // A renderer-confirmed present retires the launch cover. The Mac layer
    // remains untouched: there is no acquired slot or local drawable here.
    host.nativeDisplayPresents=q->frameID;
    if(!host.firstFrameAnnounced){
     host.firstFrameAnnounced=YES;
     [host record:@"native-display-first-present" reason:nil];
     if(host.firstFrameCallback)host.firstFrameCallback(host.firstFrameContext);
    }
    if(atomic_load(&host->stopped)){reply.status=RHG_STOPPED;return;}
    reply.frameID=q->frameID;
   }
   else if(q->op==RHG_REMOTE_ATTACH){
    if(!host.remoteMode||!host.remoteLayer||!q->surfaceID||host.remoteContextID||!RHGRemoteMetadataValid(host,q)){reply.status=RHG_REJECTED;return;}
    host.remoteLayer.contextId=q->surfaceID;host.remoteContextID=q->surfaceID;RHGAdoptRemoteMetadata(host,q);RHGFill(host,&reply);reply.surfaceID=host.remoteContextID;[host record:@"remote-layer-attached" reason:nil];[host traceRemoteStartup:@"attach"];
   }else if(q->op==RHG_REMOTE_FIRST_FRAME){
    if(host.requireMetalDevice && q->deviceRegistryID!=host.remoteDeviceRegistryID){
     [host record:@"remote-first-frame-rejected" reason:@"unexpected-metal-device"];
     reply.status=RHG_REJECTED;return;
    }
    if(!host.remoteMode||!host.remoteContextID||q->surfaceID!=host.remoteContextID||(host.firstFrameAnnounced&&!host.firstFrameFromEngine)||!RHGRemoteMetadataValid(host,q)){reply.status=RHG_REJECTED;return;}
    if(host.requireMetalDevice)host.firstTextureRegistryID=q->deviceRegistryID;
    if(host.firstFrameFromEngine){
     // The drawn frames already handed over. The display has now begun to tell
     // when a frame is shown, once: a refusal would end the game.
     host.firstFrameFromEngine=NO;RHGAdoptRemoteMetadata(host,q);RHGFill(host,&reply);reply.surfaceID=host.remoteContextID;
     [host record:@"remote-first-presentation" reason:@"after-engine-frames"];return;
    }
    RHGAdoptRemoteMetadata(host,q);host.firstFrameAnnounced=YES;RHGStartInputSelfTest(host);
    [CATransaction begin];[CATransaction setDisableActions:YES];
    if(host.firstFrameCallback)host.firstFrameCallback(host.firstFrameContext);
    [CATransaction commit];
    if(atomic_load(&host->stopped)){reply.status=RHG_STOPPED;return;}
    RHGFill(host,&reply);reply.surfaceID=host.remoteContextID;
    NSString *textureReason=q->remoteTextureFlags&RHG_REMOTE_TEXTURE_SHADER_READABLE?@"source-texture-shader-readable":q->remoteTextureFlags&RHG_REMOTE_TEXTURE_FRAMEBUFFER_ONLY?@"source-texture-framebuffer-only":@"source-texture-not-readable";
    [host record:@"remote-first-frame-transition" reason:textureReason];
   }else if(q->op==RHG_REMOTE_BLUR_PREPARED){
    if(!RHGOverlayBlurReadyAllowed(host,q)){reply.status=RHG_REJECTED;return;}
    host.overlayGPUPrepared=YES;[host record:@"overlay-gpu-prepared" reason:@"pipeline-and-hooks-ready"];
    RHGStartOverlayTransition(host,YES);RHGFill(host,&reply);reply.surfaceID=host.remoteContextID;
   }else if(q->op==RHG_REMOTE_BLUR_READY){
    if(!RHGOverlayBlurReadyAllowed(host,q)){reply.status=RHG_REJECTED;return;}
    if(!host.overlayBlurReady){host.overlayBlurReady=YES;[host record:@"overlay-gpu-blur-ready" reason:@"first-presented-frame"];}
    RHGStartOverlayTransition(host,YES);RHGFill(host,&reply);reply.surfaceID=host.remoteContextID;
   }else if(q->op==RHG_CONFIGURE){
    RHGConfigureLayer(host,q,&reply);
   }else if(q->op==RHG_ACQUIRE){
    deferred=RHGAcquireAsync(host,q,&reply);
   }else if(q->op==RHG_PRESENT){
    RHGRenderSlot*slot=host.slots.firstObject;
    if(!slot||q->frameID!=slot.frameID||q->surfaceID!=slot.surfaceID||q->configurationGeneration!=slot.generation||slot.generation!=host.configurationGeneration||!isfinite(q->presentTime)||!isfinite(q->gpuSeconds)||q->gpuSeconds<0||q->gpuSeconds>600){reply.status=RHG_REJECTED;return;}
    if(host.nativeDecoder&&!slot.packetDecoded){reply.status=RHG_REJECTED;return;}
#ifdef RHG_NATIVE_HOST_FIXTURE
    if(host.externalMetal&&!RHGTestSurfacePixel(slot.drawable.texture.iosurface,slot.packetDecoded)){
     reply.status=RHG_REJECTED;return;
    }
#endif
    host.drawable=slot.drawable;host.surfaceID=slot.surfaceID;
    if(q->presentMode>RHG_PRESENT_MIN_DURATION){reply.status=RHG_UNSUPPORTED;return;}
    BOOL transition=!host.firstFrameAnnounced&&host.firstFrameCallback!=NULL;
    if(transition){[CATransaction begin];[CATransaction setDisableActions:YES];host.metal.presentsWithTransaction=YES;}
    const BOOL first=!host.firstFrameAnnounced;
    const uint64_t presentNS=RNPNow();
    RHGNativeWindowObserver observer=host.nativeWindowObserver;
    if(first||observer){
      // Capture immutable metadata, never a drawable, slot or callback
      // context. A retired host invalidates all queued completions on main.
      const uint64_t ticket=slot.frameID+1,epoch=host.nativeWindowEpoch;
      __weak RHGHost*weakHost=host;
      [host.drawable addPresentedHandler:^(id<MTLDrawable> displayed){
        const CFTimeInterval timestamp=displayed.presentedTime;
        RNPRecord(4,presentNS,RNPNow(),ticket-1,timestamp>0&&isfinite(timestamp)?(uint64_t)(timestamp*1e9):0,0,0);
        dispatch_async(dispatch_get_main_queue(),^{
          RHGHost *live=weakHost;
          if(!live||atomic_load(&live->stopped))return;
          if(first)[live record:@"first-presentation-result" reason:timestamp>0&&isfinite(timestamp)?@"on-glass-timestamp":@"skipped-no-display-timestamp"];
          if(epoch==live.nativeWindowEpoch&&live.nativeWindowObserver)
            live.nativeWindowObserver((RHGNativeWindowFrame){.ticket=ticket,.presentedTime=timestamp,.completed=true});
        });
      }];
      if(observer){
        id<MTLTexture> texture=slot.drawable.texture;
        const uint32_t hz=slot.packetDecoded?0:(uint32_t)MAX(0,host.window.screen.maximumFramesPerSecond);
        observer((RHGNativeWindowFrame){.ticket=ticket,.requestNS=clock_gettime_nsec_np(CLOCK_UPTIME_RAW),
          .width=(uint32_t)texture.width,.height=(uint32_t)texture.height,.refreshHz=hz,
          .packetBytes=slot.packetBytes,.decodeUS=slot.decodeUS,.gpuUS=(uint32_t)(q->gpuSeconds*1e6)});
      }
    }
    RHGStallWatch *watch=host.stallWatch;
    if(watch){
      atomic_fetch_add(&watch->presented,1);
      [host.drawable addPresentedHandler:^(id<MTLDrawable> displayed){(void)displayed;atomic_fetch_add(&watch->shown,1);}];
    }
    if(q->presentMode==RHG_PRESENT_NORMAL)[host.drawable present];
    else if(q->presentMode==RHG_PRESENT_AT_TIME)[host.drawable presentAtTime:q->presentTime];
    else [host.drawable presentAfterMinimumDuration:q->presentTime];
    RNPRecord(3,presentNS,RNPNow(),slot.frameID,slot.packetBytes,(uint64_t)(q->gpuSeconds*1e9),0);
    if(transition){
      host.firstFrameAnnounced=YES;
      // This callback can only exchange views/flags. No GPU wait or display
      // capture is performed inside the first presentation transaction.
      host.firstFrameCallback(host.firstFrameContext);
      [CATransaction commit];host.metal.presentsWithTransaction=NO;
      [host record:@"first-gpu-complete-transition" reason:nil];
    }else host.firstFrameAnnounced=YES;
    // The public first-frame callback may stop/destroy its owned presentation.
    // Retirement then owns the cleared slots; never remove from that empty list
    // or acknowledge a frame as belonging to a still-live host.
    if(atomic_load(&host->stopped)){reply.status=RHG_STOPPED;return;}
    if(host.slots.firstObject!=slot){reply.status=RHG_REJECTED;return;}
    reply.frameID=slot.frameID;reply.surfaceID=slot.surfaceID;reply.configurationGeneration=slot.generation;host.frames++;
    if(host.frames==1)[host record:@"present-call" reason:nil];host.drawable=nil;[host.slots removeObjectAtIndex:0];
    if(host.stallWatch)atomic_store(&host.stallWatch->held,(unsigned)host.slots.count);
   }else if(q->op==RHG_POINTER_RESTORE){
    if(!RHGRestoreOverlayPointer(host,q)){reply.status=RHG_REJECTED;return;}RHGFill(host,&reply);
   }else if(q->op==RHG_POINTER_ASSOCIATE||q->op==RHG_POINTER_WARP||q->op==RHG_POINTER_CURSOR){
    // Focus-loss callbacks may change virtual cursor policy while Ready's UI
    // owns input. They never authorize a physical warp or pointer capture.
    if(!RHGVirtualPointerPolicyAllowed(host)){reply.status=RHG_REJECTED;reply.pointerError=kCGErrorInvalidOperation;return;}
    RHGVirtualPointer virtual={host.virtualAssociated,host.virtualInitialized,host.virtualHiddenUntilMove,host.virtualHideCount,host.virtualX,host.virtualY};
    int32_t error=RHGVirtualPointerRequest(&virtual,q->op,q->pointerAction,q->pointerX,q->pointerY,true);
    if(error){reply.status=RHG_REJECTED;reply.pointerError=error;return;}
    BOOL associationChanged=host.virtualAssociated!=virtual.associated;
    BOOL policyChanged=associationChanged||host.virtualHideCount!=virtual.hideCount||host.virtualHiddenUntilMove!=virtual.hiddenUntilMove;
    if(q->op==RHG_POINTER_WARP||host.virtualAssociated!=virtual.associated)RHGInputQueueBarrier(&host->inputQueue);
    host.virtualAssociated=virtual.associated;host.virtualInitialized=virtual.initialized;host.virtualHiddenUntilMove=virtual.hiddenUntilMove;host.virtualHideCount=virtual.hideCount;host.virtualX=virtual.x;host.virtualY=virtual.y;
    if(q->op==RHG_POINTER_WARP)RHGTraceResumeInput(host,(RHGInput){.type=q->op,.x=q->pointerX,.y=q->pointerY,.timestamp=CACurrentMediaTime()},@"guest-warp",q->pointerX,q->pointerY,YES);
    if(associationChanged&&virtual.associated&&!host.overlayVisible&&!host.pendingPointerRestoreEpoch)RHGQueuePointerSync(host);
    [host reconcilePointer];RHGFill(host,&reply);reply.pointerError=0;if(policyChanged)[host record:@"pointer-virtual-policy" reason:host.firstFrameAnnounced&&host.pointerEnabled?@"physical-owner-independent":@"physical-capture-deferred"];
   }else if(q->op==RHG_DONE){if(host.slots.count||host.acquirePending){reply.status=RHG_BUSY;return;}host.pointerEnabled=NO;[host releasePointer];[host record:@"guest-done" reason:nil];host.drawable=nil;}
   else reply.status=RHG_UNSUPPORTED;
  };
  if(!work){RHGSendReply(host,&reply);continue;}
  // Polls and pointer traffic are constant: the watch names the last other one.
  if(!RHGPointerRequest(q->op)){dispatch_async(dispatch_get_main_queue(),^{work();if(q->op!=RHG_POLL&&!deferred)RHGStallDone(host.stallWatch,q->op);if(!deferred)RHGSendReply(host,&reply);});continue;}
  RHGReply answer={.h=reply.h,.op=q->op,.requestID=q->requestID};
  __block BOOL finished=NO,guessed=NO;dispatch_semaphore_t done=dispatch_semaphore_create(0);
  dispatch_async(dispatch_get_main_queue(),^{
   work();os_unfair_lock_lock(&host->knownLock);finished=YES;
   if(guessed)host->ahead--;
   if(!host->ahead&&reply.status==RHG_OK){host->known=reply;host->knownWindow=q->op>=RHG_WINE_HELLO?((const RHGWineRequest*)(const void*)q)->windowID:0;}
   os_unfair_lock_unlock(&host->knownLock);dispatch_semaphore_signal(done);
  });
  if(dispatch_semaphore_wait(done,dispatch_time(DISPATCH_TIME_NOW,4*NSEC_PER_MSEC))){
   os_unfair_lock_lock(&host->knownLock);guessed=!finished&&RHGGuess(host,q,&answer);os_unfair_lock_unlock(&host->knownLock);
   if(guessed){RHGNoteBusy();RHGSendReply(host,&answer);continue;}
   dispatch_semaphore_wait(done,DISPATCH_TIME_FOREVER);
  }
  RHGSendReply(host,&reply);
 }}
}
static RHGHostRef RHGHostCreateCommon(void*windowPointer,bool hud,bool remote,uint64_t existingDeviceRegistryID,const char*expectedExecutable,const char*diagnosticPath){
 if(!NSThread.isMainThread||!windowPointer||!expectedExecutable||!diagnosticPath||RHGHasRetiredPool()||(remote&&(!existingDeviceRegistryID||![NSClassFromString(@"CALayerHost") instancesRespondToSelector:@selector(setContextId:)])))return NULL;
 NSWindow*window=(__bridge NSWindow*)windowPointer;RHGHost*host=[RHGHost new];host.window=window;host.expectedExecutable=[NSString stringWithUTF8String:expectedExecutable];host.metalHUD=hud;host.remoteMode=remote;host.remoteDeviceRegistryID=existingDeviceRegistryID;host.remotePixelFormat=MTLPixelFormatBGRA8Unorm;host.externalFrameGroup=dispatch_group_create();host.externalFrameLock=[NSLock new];if(!host.externalFrameGroup||!host.externalFrameLock)return NULL;if(remote)host.pipelineDepth=0;
 host.diagnosticFD=open(diagnosticPath,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);if(host.diagnosticFD<0)return NULL;
 if(!remote){host.device=MTLCreateSystemDefaultDevice();if(!host.device)return NULL;}
 host.service=[@RHG_SERVICE_PREFIX stringByAppendingString:NSUUID.UUID.UUIDString.lowercaseString];arc4random_buf(host->nonce,sizeof host->nonce);NSMutableString*hex=[NSMutableString new];for(unsigned i=0;i<RHG_NONCE_BYTES;i++)[hex appendFormat:@"%02x",host->nonce[i]];host.nonceString=hex;
 RHGView*view=[[RHGView alloc]initWithFrame:(NSRect){NSZeroPoint,window.contentView.frame.size}];view.autoresizingMask=NSViewWidthSizable|NSViewHeightSizable;view.owner=host;view.wantsLayer=YES;host.view=view;
 if(remote){
   host.remoteLayer=(CALayer<RHGRemoteLayerHosting>*)view.layer;
   host.remoteLayer.opaque=YES;
   if(!RHGRemoteGeometry(host,YES))return NULL;
 }else{
 CAMetalLayer*layer=[CAMetalLayer layer];layer.device=host.device;layer.pixelFormat=MTLPixelFormatBGRA8Unorm;layer.framebufferOnly=YES;layer.opaque=YES;layer.backgroundColor=NSColor.blackColor.CGColor;layer.contentsScale=window.backingScaleFactor;layer.drawableSize=CGSizeMake(MAX(1,view.bounds.size.width*window.backingScaleFactor),MAX(1,view.bounds.size.height*window.backingScaleFactor));layer.maximumDrawableCount=3;layer.allowsNextDrawableTimeout=YES;view.layer=layer;layer.presentsWithTransaction=NO;host.metal=layer;
 if(hud)layer.developerHUDProperties=@{@"mode":@"main",@"MTL_HUD_ENABLED":@1,@"MTL_HUD_DISABLE_MENU_BAR":@1,@"MTL_HUD_ALIGNMENT":@"topleft",@"MTL_HUD_ELEMENTS":@"device,layersize,fps,framenumber,frameinterval,frameintervalgraph,presentdelay"};
 }
 __weak RHGHost *weak=host;
 [host refreshConsoleSession];
 host.pointerTimer=[NSTimer timerWithTimeInterval:.1 repeats:YES block:^(NSTimer*t){(void)t;[weak refreshConsoleSession];[weak reconcilePointer];}];
 [NSRunLoop.mainRunLoop addTimer:host.pointerTimer forMode:NSRunLoopCommonModes];
 NSNotificationCenter *normal=NSNotificationCenter.defaultCenter,*workspace=NSWorkspace.sharedWorkspace.notificationCenter;
 for(NSNotificationName name in @[NSApplicationWillResignActiveNotification,NSApplicationWillTerminateNotification,NSWindowWillExitFullScreenNotification,NSWindowWillCloseNotification]){
  id token=[normal addObserverForName:name object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification*n){RHGHost*h=weak;if(!h)return;if(n.object!=NSApp&&n.object!=h.window)return;[h invalidateConsoleSession];if([n.name isEqualToString:NSWindowWillExitFullScreenNotification])h.pointerFullscreenSuspended=YES;else h.pointerSuspended=YES;[h releasePointer];}];[host.pointerObservers addObject:@[normal,token]];
 }
 for(NSNotificationName name in @[NSApplicationDidBecomeActiveNotification,NSWindowDidBecomeKeyNotification,NSWindowDidResignKeyNotification,NSWindowDidChangeOcclusionStateNotification,NSWindowDidEnterFullScreenNotification]){
  id token=[normal addObserverForName:name object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification*n){RHGHost*h=weak;if(!h)return;if(n.object!=NSApp&&n.object!=h.window)return;[h invalidateConsoleSession];[h refreshConsoleSession];if([n.name isEqualToString:NSWindowDidEnterFullScreenNotification])h.pointerFullscreenSuspended=NO;if([n.name isEqualToString:NSApplicationDidBecomeActiveNotification]||[n.name isEqualToString:NSWindowDidBecomeKeyNotification])h.pointerSuspended=NO;[h reconcilePointer];}];[host.pointerObservers addObject:@[normal,token]];
 }
 for(NSNotificationName name in @[NSWorkspaceSessionDidResignActiveNotification,NSWorkspaceScreensDidSleepNotification,NSWorkspaceActiveSpaceDidChangeNotification,NSWorkspaceSessionDidBecomeActiveNotification,NSWorkspaceScreensDidWakeNotification]){
  id token=[workspace addObserverForName:name object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification*n){RHGHost*h=weak;if(!h)return;[h invalidateConsoleSession];if(n.name==NSWorkspaceSessionDidResignActiveNotification||n.name==NSWorkspaceScreensDidSleepNotification){h.pointerSuspended=YES;[h releasePointer];}else{h.pointerSuspended=NO;[h refreshConsoleSession];[h reconcilePointer];}}];[host.pointerObservers addObject:@[workspace,token]];
 }
 mach_port_t port=MACH_PORT_NULL;if(mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&port)!=KERN_SUCCESS)return NULL;host.port=port;
 if(mach_port_insert_right(mach_task_self(),host.port,host.port,MACH_MSG_TYPE_MAKE_SEND)!=KERN_SUCCESS||bootstrap_register(bootstrap_port,(char*)host.service.UTF8String,host.port)!=KERN_SUCCESS)return NULL;
 host.stallWatch=RHGStallWatchStart();
 [host record:@"host-ready" reason:nil];dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE,0),^{RHGServe(host);dispatch_async(dispatch_get_main_queue(),^{[host shutdown];host.view.owner=nil;host.view=nil;host.metal=nil;host.remoteLayer=nil;});});return (__bridge_retained RHGHostRef)host;
}
RHGHostRef RHGHostCreate(void*window,bool hud,const char*expectedExecutable,const char*diagnosticPath){return RHGHostCreateCommon(window,hud,false,0,expectedExecutable,diagnosticPath);}
RHGHostRef RHGHostCreateRemote(void*window,uint64_t existingDeviceRegistryID,const char*expectedExecutable,const char*diagnosticPath){return RHGHostCreateCommon(window,false,true,existingDeviceRegistryID,expectedExecutable,diagnosticPath);}
bool RHGHostEnableExternalMetal(RHGHostRef ref){
 if(!ref||!NSThread.isMainThread)return false;
 RHGHost *host=(__bridge RHGHost*)ref;
 if(host.remoteMode||!host.metal||host.guestPID||host.configured||host.slots.count||
    host.acquirePending||atomic_load(&host->stopped))return false;
 // Apple can allocate losslessly compressed framebuffer-only drawables.
 // The Ready renderer writes BGRA rows, whose layout the guest also checks.
 host.metal.framebufferOnly=NO;
 host.externalMetal=!host.metal.framebufferOnly;
 return host.externalMetal;
}
bool RHGHostEnableNativeDisplay(RHGHostRef ref,uint64_t registryID){
 if(!ref||!NSThread.isMainThread||!registryID)return false;
 RHGHost *host=(__bridge RHGHost*)ref;
 if(!host.externalMetal||host.remoteMode||host.nativeDecoder||host.nativeDisplayRegistryID||host.guestPID||
    host.configured||host.slots.count||host.acquirePending||atomic_load(&host->stopped))return false;
 host.nativeDisplayRegistryID=registryID;
 [host record:@"native-display-admitted" reason:nil];
 return true;
}
bool RHGHostEnableNativePyrowave(RHGHostRef ref){
 if(!ref||!NSThread.isMainThread)return false;
 RHGHost *host=(__bridge RHGHost*)ref;
 if(!host.externalMetal||host.remoteMode||host.nativeDecoder||host.nativeDisplayRegistryID||
    host.guestPID||host.configured||host.slots.count||host.acquirePending||atomic_load(&host->stopped))return false;
 host.nativeDecoder=[RHGNativeDecoder new];
 return host.nativeDecoder!=nil;
}
void RHGHostSetNativeWindowObserver(RHGHostRef ref,RHGNativeWindowObserver observer){
 if(!ref||!NSThread.isMainThread)return;
 RHGHost *host=(__bridge RHGHost*)ref;
 if(observer&&(!host.externalMetal||host.nativeDisplayRegistryID||host.remoteMode||
               host.guestPID||host.configured||atomic_load(&host->stopped)))return;
 host.nativeWindowEpoch++;
 host.nativeWindowObserver=observer;
}
uint64_t RHGHostNativeDisplayPresentCount(RHGHostRef ref){
 if(!ref||!NSThread.isMainThread)return 0;
 return ((__bridge RHGHost*)ref).nativeDisplayPresents;
}
bool RHGHostRequireMetalDevice(RHGHostRef ref,uint64_t registryID){
 if(!ref||!NSThread.isMainThread||!registryID)return false;
 RHGHost *host=(__bridge RHGHost*)ref;
 if(!host.remoteMode||host.remoteDeviceRegistryID!=registryID||host.guestPID||
    host.wineScene||atomic_load(&host->stopped))return false;
 host.requireMetalDevice=YES;
 return true;
}
bool RHGHostAllowWineLoaderAliases(RHGHostRef ref){
 if(!ref||!NSThread.isMainThread)return false;
 RHGHost*host=(__bridge RHGHost*)ref;
 if(!host.remoteMode||host.guestPID||host.wineScene||atomic_load(&host->stopped))return false;
 const char*path=host.expectedExecutable.fileSystemRepresentation;struct stat file;
 if(!path||lstat(path,&file)!=0||!S_ISREG(file.st_mode)||file.st_uid!=geteuid()||(file.st_mode&0022))return false;
 host.wineLoaderIdentity=(RHGWineLoaderIdentity){.device=file.st_dev,.inode=file.st_ino,.enabled=YES};
 return true;
}
bool RHGHostEnableWineWindowSession(RHGHostRef ref){
 if(!ref||!NSThread.isMainThread)return false;RHGHost*host=(__bridge RHGHost*)ref;
 if(!host.remoteMode||host.guestPID||host.wineScene||atomic_load(&host->stopped))return false;
 Class sceneClass=NSClassFromString(@"RHGWineScene");if(!sceneClass)return false;
 host.wineScene=[[(id)sceneClass alloc]initWithView:host.view expectedExecutable:host.expectedExecutable deviceRegistryID:host.remoteDeviceRegistryID];
 host.wineScene.wineLoaderIdentity=host.wineLoaderIdentity;
 host.wineScene.externalFrameOnly=host.externalFrameOutput;
 __weak RHGHost*weak=host;
 host.wineScene.changed=^{RHGHost*h=weak;if(!h||atomic_load(&h->stopped))return;
  BOOL identityChanged=h.guestPID!=h.wineScene.activePID||h.wineActiveWindow!=h.wineScene.activeWindow;
  if(identityChanged&&h.guestPID&&h.wineActiveWindow)[h.wineScene storePointer:(RHGVirtualPointer){h.virtualAssociated,h.virtualInitialized,h.virtualHiddenUntilMove,h.virtualHideCount,h.virtualX,h.virtualY} pid:h.guestPID window:h.wineActiveWindow];
  h.wineActiveWindow=h.wineScene.activeWindow;
  h.guestPID=h.wineScene.activePID;h.remoteContextID=h.wineScene.activeContext;
  if(identityChanged){
   RHGVirtualPointer value=[h.wineScene pointerForPID:h.guestPID window:h.wineActiveWindow];
   h.virtualAssociated=value.associated;h.virtualInitialized=value.initialized;h.virtualHiddenUntilMove=value.hiddenUntilMove;h.virtualHideCount=value.hideCount;h.virtualX=value.x;h.virtualY=value.y;
   h.lastFocus=NO;h.lastInputEligible=NO;h.pendingPointerRestoreEpoch=0;h.overlayPointerSnapshotValid=NO;RHGInputQueueClear(&h->inputQueue);RHGInputQueueClear(&h->resumeInputQueue);
  }
  BOOL available=h.wineScene.hasSurface;
  if(available&&!h.firstFrameAnnounced){h.firstFrameAnnounced=YES;if(!h.externalFrameOutput&&h.firstFrameCallback)h.firstFrameCallback(h.firstFrameContext);[h record:h.externalFrameOutput?@"wine-first-frame-handoff-copied":@"wine-first-window-ready" reason:h.externalFrameOutput?@"iosurface-copied-to-bounded-sink":h.wineScene.bitmapActive?@"appkit-paint":h.wineScene.activeKind==RHG_WINDOW_OPENGL?@"opengl-presentation":@"metal-presentation"];}
  uint32_t kind=available?(h.wineScene.bitmapActive?RHG_WINE_BITMAP:RHG_WINE_METAL):0;
  if(h.wineSurfaceKind!=kind){h.wineSurfaceKind=kind;if(h.surfaceAvailabilityCallback)h.surfaceAvailabilityCallback(h.surfaceAvailabilityContext,kind);}
  [h record:@"wine-window-state" reason:nil];
  if(h.wineWindowsChangedCallback)h.wineWindowsChangedCallback(h.wineWindowsChangedContext);
  [h reconcilePointer];
 };
 [host.wineScene resize:host.view.bounds.size scale:host.window.backingScaleFactor];return true;
}
bool RHGHostEnableWineExternalFrameOutput(RHGHostRef ref,void*context,RHGHostExternalFrameHandoffCallback callback){
 if(!ref||!context||!callback||!NSThread.isMainThread)return false;RHGHost*host=(__bridge RHGHost*)ref;
 if(!host.remoteMode||host.guestPID||host.wineScene||host.externalFrameOutput||atomic_load(&host->stopped))return false;
 /* Callback context must remain valid through RHGHostStop/RHGHostDestroy.
  * It must synchronously copy IOSurface bytes into bounded owned storage on
  * ACCEPTED; the host retains no IOSurface after it sends that acknowledgement. */
 [host.externalFrameLock lock];if(host.externalFrameStopping){[host.externalFrameLock unlock];return false;}host.externalFrameContext=context;host.externalFrameCallback=callback;host.externalFrameOutput=YES;[host.externalFrameLock unlock];
 if(!RHGHostEnableWineWindowSession(ref)){[host.externalFrameLock lock];host.externalFrameContext=NULL;host.externalFrameCallback=NULL;host.externalFrameOutput=NO;[host.externalFrameLock unlock];return false;}
 return true;
}
bool RHGHostStopAndWaitExternalFrames(RHGHostRef ref,uint32_t timeoutMilliseconds){
 if(!ref||timeoutMilliseconds>30000)return false;RHGHost*host=(__bridge RHGHost*)ref;
 RHGHostStop(ref);
 if(!host.externalFrameGroup||dispatch_group_wait(host.externalFrameGroup,dispatch_time(DISPATCH_TIME_NOW,(int64_t)timeoutMilliseconds*NSEC_PER_MSEC))!=0)return false;
 [host.externalFrameLock lock];host.externalFrameCallback=NULL;host.externalFrameContext=NULL;[host.externalFrameLock unlock];return true;
}
void RHGHostSetSurfaceAvailabilityCallback(RHGHostRef ref,void*context,RHGHostSurfaceAvailabilityCallback callback){if(ref)RHGMainSync(^{RHGHost*h=(__bridge RHGHost*)ref;h.surfaceAvailabilityContext=context;h.surfaceAvailabilityCallback=callback;});}
uint32_t RHGHostCopyWineWindows(RHGHostRef ref,RHGHostWineWindow*windows,uint32_t capacity){
 if(!ref||!windows||!capacity||!NSThread.isMainThread)return 0;
 RHGHost*h=(__bridge RHGHost*)ref;return [h.wineScene copyWindows:windows capacity:MIN(capacity,RHG_HOST_WINE_MAX_WINDOWS)];
}
bool RHGHostFocusWineWindow(RHGHostRef ref,int32_t pid,uint32_t version,uint64_t window,uint64_t generation){
 if(!ref||!NSThread.isMainThread)return false;RHGHost*h=(__bridge RHGHost*)ref;
 return !atomic_load(&h->stopped)&&[h.wineScene focusWindow:window pid:pid version:version generation:generation];
}
void RHGHostSetWineWindowsChangedCallback(RHGHostRef ref,void*context,RHGHostWineWindowsChangedCallback callback){if(ref)RHGMainSync(^{RHGHost*h=(__bridge RHGHost*)ref;h.wineWindowsChangedContext=context;h.wineWindowsChangedCallback=callback;});}
void RHGHostSetWineCardPresentation(RHGHostRef ref,bool enabled){if(ref)RHGMainSync(^{((__bridge RHGHost*)ref).wineScene.cardPresentation=enabled;});}
bool RHGHostWineCardsActive(RHGHostRef ref){return ref&&NSThread.isMainThread&&((__bridge RHGHost*)ref).wineScene.cardsActive;}
bool RHGHostMoveWineCard(RHGHostRef ref,int32_t direction){return ref&&NSThread.isMainThread&&[((__bridge RHGHost*)ref).wineScene moveCard:direction];}
bool RHGHostWineLiveOverlaySupported(RHGHostRef ref){return ref&&((__bridge RHGHost*)ref).wineScene.liveOverlaySupported&&!((__bridge RHGHost*)ref).wineScene.bitmapActive;}
void*RHGHostGetView(RHGHostRef ref){return ref?(__bridge void*)((__bridge RHGHost*)ref).view:NULL;}
const char*RHGHostService(RHGHostRef ref){return ref?((__bridge RHGHost*)ref).service.UTF8String:NULL;}
const char*RHGHostNonce(RHGHostRef ref){return ref?((__bridge RHGHost*)ref).nonceString.UTF8String:NULL;}
bool RHGHostRemoteLayerAttached(RHGHostRef ref){
 if(!ref)return false;__block bool attached=false;
 RHGMainSync(^{RHGHost*host=(__bridge RHGHost*)ref;attached=host.remoteMode&&host.remoteContextID!=0&&!atomic_load(&host->stopped);});
 return attached;
}
bool RHGHostAnnounceEngineFirstFrame(RHGHostRef ref){
 if(!ref)return false;__block bool announced=false;
 RHGMainSync(^{RHGHost*host=(__bridge RHGHost*)ref;
  if(!host.remoteMode||!host.remoteContextID||host.firstFrameAnnounced||atomic_load(&host->stopped))return;
  host.firstFrameAnnounced=YES;host.firstFrameFromEngine=YES;announced=true;
  [CATransaction begin];[CATransaction setDisableActions:YES];
  if(host.firstFrameCallback)host.firstFrameCallback(host.firstFrameContext);
  [CATransaction commit];
  [host record:@"remote-first-frame-transition" reason:@"engine-frames-shown"];
 });
 return announced;
}
void RHGHostSetFirstFrameCallback(RHGHostRef ref,void*context,RHGHostFirstFrameCallback callback){if(ref)RHGMainSync(^{RHGHost*host=(__bridge RHGHost*)ref;host.firstFrameContext=context;host.firstFrameCallback=callback;});}
void RHGHostSetPointerEnabled(RHGHostRef ref,bool enabled){if(ref)RHGMainSync(^{RHGHost*host=(__bridge RHGHost*)ref;if(host.pointerEnabled!=enabled)host.pointerRetryBlocked=NO;if(enabled&&(host.window.styleMask&NSWindowStyleMaskFullScreen)&&host.window.isOnActiveSpace)host.pointerFullscreenSuspended=NO;host.pointerEnabled=enabled;[host reconcilePointer];});}
void RHGHostSetOverlayVisible(RHGHostRef ref,bool visible){if(ref)RHGMainSync(^{
 RHGHost*host=(__bridge RHGHost*)ref;if(host.overlayVisible==visible)return;
 if(host.overlayEpoch==UINT64_MAX){[host shutdown];return;}
 host.overlayEpoch++;host.overlayVisible=visible;host.overlayBlurReady=NO;host.overlayGPUPrepared=NO;
 host.overlayDesiredVisible=visible;host.overlayUIReady=NO;
 if(visible){
  host.pendingPointerRestoreEpoch=0;
  RHGInputQueueClear(&host->resumeInputQueue);
  host->overlayPointerSnapshot=(RHGVirtualPointer){host.virtualAssociated,host.virtualInitialized,host.virtualHiddenUntilMove,host.virtualHideCount,host.virtualX,host.virtualY};host.overlayPointerSnapshotValid=YES;
 }else if(host.overlayPointerSnapshotValid){
  // AppKit may deliver queued UI motion after replacing the content view.
  // Such events predate this game-input generation and must not move it.
  host.pointerInputNotBeforeTime=CACurrentMediaTime();
  if(host.inputTraceEnabled){host.resumeMotionTraceBudget=16;host.resumeWarpTraceBudget=6;}
  host->overlayPointerResumeSnapshot=host->overlayPointerSnapshot;host.pendingPointerRestoreEpoch=host.overlayEpoch;
  host.virtualX=host->overlayPointerSnapshot.x;host.virtualY=host->overlayPointerSnapshot.y;
  host.virtualInitialized=host->overlayPointerSnapshot.initialized;
  // Hide/show operations still balance across native focus callbacks. Restore
  // only game position, never overwrite the current association/hide policy.
  host.overlayPointerSnapshotValid=NO;
 }
 RHGInputQueueClear(&host->inputQueue);
 RHGInput focus={0};focus.type=RHG_FOCUS;focus.timestamp=CACurrentMediaTime();
 BOOL liveWine=host.wineScene.liveOverlaySupported;
 if(liveWine)focus.keyCode=visible?2:3;
 if(liveWine&&!visible&&host.pendingPointerRestoreEpoch){focus.button=1;focus.modifiers=host.pendingPointerRestoreEpoch;}
 RHGInput state={0};state.type=RHG_OVERLAY_STATE;state.keyCode=visible?1:0;
 state.button=visible&&host.overlayGPUBlurEnabled?1:0;state.modifiers=host.overlayEpoch;state.timestamp=focus.timestamp;
 if(((visible||liveWine)&&!RHGInputQueuePush(&host->inputQueue,focus))||!RHGInputQueuePush(&host->inputQueue,state)){
  [host record:@"input-rejected" reason:@"overlay-state-queue-overflow"];[host shutdown];return;
 }
 host.lastFocus=liveWine?[host wineActivationEligible]:NO;host.lastInputEligible=NO;if(visible)[host releasePointer];else{[host.overlayBlurPlaceholder removeFromSuperview];host.overlayBlurPlaceholder=nil;[host reconcilePointer];}
 [host record:@"overlay-state" reason:visible?@"opened":@"closed"];
});}
void RHGHostSetOverlayGPUBlurEnabled(RHGHostRef ref,bool enabled){if(ref)RHGMainSync(^{((__bridge RHGHost*)ref).overlayGPUBlurEnabled=enabled;});}
void RHGHostSetOverlayBlurReadyCallback(RHGHostRef ref,void*context,RHGHostOverlayBlurReadyCallback callback){if(ref)RHGMainSync(^{RHGHost*h=(__bridge RHGHost*)ref;h.overlayBlurReadyContext=context;h.overlayBlurReadyCallback=callback;});}
void RHGHostSetOverlayBlurUnavailableCallback(RHGHostRef ref,void*context,RHGHostOverlayBlurReadyCallback callback){if(ref)RHGMainSync(^{RHGHost*h=(__bridge RHGHost*)ref;h.overlayBlurUnavailableContext=context;h.overlayBlurUnavailableCallback=callback;});}
void RHGHostSetOverlayBlurPlaceholderView(RHGHostRef ref,void*view){if(ref)RHGMainSync(^{RHGHost*h=(__bridge RHGHost*)ref;h.overlayBlurPlaceholder=view?(__bridge NSView*)view:nil;});}
void RHGHostSetOverlayUIReady(RHGHostRef ref,bool ready){if(ref)RHGMainSync(^{RHGHost*h=(__bridge RHGHost*)ref;h.overlayUIReady=ready;if(ready){[h record:@"overlay-ui-ready" reason:@"cached-ui-frame-ready"];RHGStartOverlayTransition(h,YES);}});}
void RHGHostRequestOverlayTransition(RHGHostRef ref,bool visible){if(ref)RHGMainSync(^{RHGHost*h=(__bridge RHGHost*)ref;h.overlayDesiredVisible=visible;RHGStartOverlayTransition(h,visible);});}
bool RHGHostGetOverlayTransition(RHGHostRef ref,RHGOverlayTransition*transition,uint64_t*epoch){
 if(!ref||!transition||!epoch||!NSThread.isMainThread)return false;RHGHost*h=(__bridge RHGHost*)ref;
 if(!h.overlayTransitionEpoch||h.overlayTransitionEpoch!=h.overlayEpoch)return false;*transition=h->overlayTransition;*epoch=h.overlayEpoch;return true;
}
bool RHGHostPointerCaptured(RHGHostRef ref){return ref&&NSThread.isMainThread?((__bridge RHGHost*)ref)->pointer.captured:false;}
void RHGHostStop(RHGHostRef ref){if(ref)RHGMainSync(^{[((__bridge RHGHost*)ref)shutdown];});}
void RHGHostDestroy(RHGHostRef ref){if(ref){RHGHost*host=(__bridge RHGHost*)ref;RHGHostStop(ref);if(host.externalFrameOutput&&!RHGHostStopAndWaitExternalFrames(ref,500))return;CFRelease((CFTypeRef)ref);}}
void RHGHostResize(RHGHostRef ref){if(ref)RHGMainSync(^{RHGHost*host=(__bridge RHGHost*)ref;if(host.remoteMode){RHGRemoteGeometry(host,NO);[host.wineScene resize:host.view.bounds.size scale:host.window.backingScaleFactor];return;}host.metal.contentsScale=host.window.backingScaleFactor;if(!host.configured)host.metal.drawableSize=CGSizeMake(MAX(1,host.view.bounds.size.width*host.window.backingScaleFactor),MAX(1,host.view.bounds.size.height*host.window.backingScaleFactor));});}
uint32_t RHGHostWindowNumber(RHGHostRef ref){return ref?(uint32_t)((__bridge RHGHost*)ref).window.windowNumber:0;}
uint64_t RHGHostSurfacePresentCount(RHGHostRef ref){
 if(!ref||!NSThread.isMainThread)return 0;
 RHGHost *host=(__bridge RHGHost*)ref;
 return host.remoteMode?0:host.frames;
}
int32_t RHGHostGuestPID(RHGHostRef ref){return ref?((__bridge RHGHost*)ref).guestPID:0;}
