/* SPDX-License-Identifier: GPL-3.0-only */
/* Explicitly loaded Wine window-session extension. Default mode retains every
 * original window/layer unchanged. Explicit external-only mode appends one
 * bounded IOSurface copy to the actual Wine producer command buffer and hands
 * a local Mach right to Ready only after producer GPU completion. */
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <IOSurface/IOSurface.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import "RHGOverlayTransition.h"
#import <objc/runtime.h>
#import <servers/bootstrap.h>
#import <stdatomic.h>
#import <pthread.h>
#import <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#import "RHGWineProtocol.h"
#import "ReadyCursorImage.h"
#import "../Recipes/WineHosting/ready_wine_hosted.h"
@interface RWYWindow:NSObject {
@public struct rwh_session_window state;
@public __weak id<CAMetalDrawable> candidates[3];
@public uint64_t registrations[3];
}
@property(nonatomic,weak)CAMetalLayer*layer;
@property(atomic)BOOL closed,presented;
@property(atomic)uint64_t epoch;
@property(nonatomic)unsigned observed;
@end
@implementation RWYWindow @end
@interface RWYFrameSlot:NSObject
@property(nonatomic,strong)id surfaceObject;
@property(nonatomic,strong)id<MTLTexture> texture;
@property(nonatomic)uint64_t frameID,windowID,generation,deviceRegistryID;
@property(nonatomic)uint32_t contextID,width,height,pixelFormat,flags,bytesPerRow;
@property(nonatomic,copy)NSString*colorSpaceName;
@property(nonatomic)BOOL completed,sending;
@end
@implementation RWYFrameSlot @end
static void rwyReleaseFrameSlot(RWYFrameSlot*slot);
@interface RWYFrameReservation:NSObject
@property(nonatomic,strong)RWYFrameSlot*slot;
@property(nonatomic,strong)id sourceTexture;
@property(nonatomic,strong)id<CAMetalDrawable> sourceDrawable;
@property(nonatomic)BOOL submitted,completed;
@end
@implementation RWYFrameReservation
-(void)dealloc{if(!_submitted&&!_completed&&_slot)rwyReleaseFrameSlot(_slot);}
@end
static NSMutableDictionary<NSNumber*,RWYWindow*>*rwyWindows;
static NSMapTable<CAMetalLayer*,RWYWindow*>*rwyLayers;
static NSHashTable<CAMetalLayer*>*rwyPrepared;
static NSMutableDictionary<NSValue*,NSValue*>*rwyOriginal;
static NSMutableDictionary<NSValue*,NSValue*>*rwyMethods;
static struct rwh_driver_callbacks rwyCallbacks;
static void*rwyUser;
static mach_port_t rwyPeer,rwyReceive;
static uint8_t rwyNonce[RHG_NONCE_BYTES];
static pthread_mutex_t rwyRPC=PTHREAD_MUTEX_INITIALIZER;
static uint64_t rwySequence,rwyInputSequence,rwyRegistration;
static BOOL rwyCursorImages;
static BOOL rwyTitles,rwyWindowPointers,rwySourceGeometry,rwyInputGate,rwyLiveOverlay,rwyOverlayOpen;
static _Atomic bool rwyExternalOutputRequested,rwyExternalOutputActive;
static _Atomic uint64_t rwyExternalPrimaryWindow;
static uint64_t rwyFrameSequence,rwyLastAcknowledgedFrameID;
static _Atomic uint64_t rwyFrameDropped;
static _Atomic bool rwyStopDiagnosticWritten;
static _Atomic unsigned rwyPrepareDiagnosticEvents,rwyNextDiagnosticEvents,rwyNextDiagnosticLayerCount;
static NSHashTable<CAMetalLayer*>*rwyNextDiagnosticLayers;
static NSMutableArray<RWYFrameSlot*>*rwyFrameSlots;
static NSMutableDictionary<NSString*,NSValue*>*rwyBufferOriginals;
static NSMutableDictionary<NSString*,NSValue*>*rwyBufferMethods;
static NSMutableDictionary<NSString*,NSValue*>*rwyQueueOriginals;
static NSMutableDictionary<NSString*,NSValue*>*rwyQueueMethods;
static dispatch_queue_t rwyFrameWorker;
static _Atomic bool rwyFrameClosing;
static char rwyFramePresentIntentsKey;
static NSLock*rwyHookLock;
static RHGReply rwyMetadata;
static _Atomic bool rwyInitialized,rwyStopped,rwyObserving;
static _Atomic(uintptr_t)rwyFastClass,rwyFastNative;
static id rwyNext(CAMetalLayer*layer,SEL selector);
static void rwyReady(uint64_t hwnd,uint64_t generation,uint32_t context);
static void rwyTraceLayer(_Atomic unsigned*counter,unsigned limit,const char*stage,const char*reason,CAMetalLayer*layer){
 unsigned ordinal=atomic_fetch_add(counter,1);if(ordinal>=limit)return;BOOL main=NSThread.isMainThread;
 BOOL isMetalLayer=layer&&[layer isKindOfClass:CAMetalLayer.class];
 const char*name=layer?class_getName(object_getClass(layer)):"none";int framebufferOnly=isMetalLayer&&main?layer.framebufferOnly:-1;
 int extendedDynamicRange=isMetalLayer&&main?layer.wantsExtendedDynamicRangeContent:-1;
 fprintf(stderr,"{\"type\":\"wine-window-session\",\"stage\":\"%s\",\"reason\":\"%s\",\"ordinal\":%u,\"class\":\"%s\",\"mainThread\":%s,\"framebufferOnly\":%d,\"extendedDynamicRange\":%d,\"externalOutputRequested\":%s}\n",
  stage,reason,ordinal,name?name:"unknown",main?"true":"false",framebufferOnly,extendedDynamicRange,atomic_load(&rwyExternalOutputRequested)?"true":"false");fflush(stderr);
}
static BOOL rwyTraceFirstNextForLayer(CAMetalLayer*layer){
 if(!layer)return NO;@synchronized([CAMetalLayer class]){
  if(!rwyNextDiagnosticLayers)rwyNextDiagnosticLayers=[NSHashTable weakObjectsHashTable];
  if([rwyNextDiagnosticLayers containsObject:layer]||atomic_load(&rwyNextDiagnosticLayerCount)>=8)return NO;
  atomic_fetch_add(&rwyNextDiagnosticLayerCount,1);[rwyNextDiagnosticLayers addObject:layer];return YES;
 }
}
static void rwyStopAt(const char*caller,int line){
 atomic_store(&rwyFrameClosing,true);atomic_store(&rwyStopped,true);
 if(!atomic_exchange(&rwyStopDiagnosticWritten,true)){fprintf(stderr,"{\"type\":\"wine-window-session\",\"stage\":\"rwy-stop\",\"caller\":\"%s\",\"line\":%d}\n",caller?caller:"unknown",line);fflush(stderr);}
 _exit(78);
}
#define rwyStop() rwyStopAt(__func__,__LINE__)
static void rwySetup(void){static dispatch_once_t once;dispatch_once(&once,^{rwyWindows=[NSMutableDictionary new];rwyLayers=[NSMapTable weakToStrongObjectsMapTable];rwyPrepared=[NSHashTable weakObjectsHashTable];rwyOriginal=[NSMutableDictionary new];rwyMethods=[NSMutableDictionary new];rwyFrameSlots=[NSMutableArray new];rwyBufferOriginals=[NSMutableDictionary new];rwyBufferMethods=[NSMutableDictionary new];rwyQueueOriginals=[NSMutableDictionary new];rwyQueueMethods=[NSMutableDictionary new];rwyFrameWorker=dispatch_queue_create("ready.wine.external.frame-handoff",DISPATCH_QUEUE_SERIAL);rwyHookLock=[NSLock new];atomic_store(&rwyFrameClosing,false);});}
static BOOL rwyPendingMetal(void){for(CAMetalLayer*layer in rwyPrepared){RWYWindow*w=[rwyLayers objectForKey:layer];if(!w||(!w.closed&&!w.presented))return YES;}return NO;}
static BOOL rwyReply(RHGReply*r,uint32_t op,uint64_t sequence){
 BOOL header=!(r->h.msgh_bits&MACH_MSGH_BITS_COMPLEX)&&r->h.msgh_size==sizeof(*r)&&r->magic==RHG_MAGIC&&r->version==RHG_VERSION&&r->op==op&&r->requestID==sequence&&r->eventCount<=RHG_MAX_EVENTS&&r->status<=RHG_UNSUPPORTED;
 if(!header)return NO;
 /* A deliberate rejection is a valid protocol reply, not a broken transport.
  * Rejections need not carry successful-frame metadata. */
 if(r->status!=RHG_OK)return YES;
 return r->window&&r->width&&r->height&&r->width<=8192&&r->height<=8192&&r->deviceRegistryID&&isfinite(r->logicalWidth)&&isfinite(r->logicalHeight)&&r->logicalWidth>0&&r->logicalHeight>0&&r->logicalWidth<=16384&&r->logicalHeight<=16384;
}
static NSString*rwyHookKey(Class type,SEL selector){return [NSString stringWithFormat:@"%p:%s",type,sel_getName(selector)];}
static IMP rwyHookOriginal(id object,SEL selector,NSMutableDictionary*originals){
 [rwyHookLock lock];IMP result=NULL;
 for(Class type=object_getClass(object);type&&!result;type=class_getSuperclass(type))result=(IMP)[originals[rwyHookKey(type,selector)]pointerValue];
 [rwyHookLock unlock];return result;
}
static BOOL rwyInstallMethod(Class type,SEL selector,IMP hook,NSMutableDictionary*originals,NSMutableDictionary*methods){
 [rwyHookLock lock];
 Method inherited=class_getInstanceMethod(type,selector);if(!inherited){[rwyHookLock unlock];return NO;}
 IMP original=method_getImplementation(inherited);if(original==hook){[rwyHookLock unlock];return YES;}
 NSString*key=rwyHookKey(type,selector);IMP saved=(IMP)[originals[key]pointerValue];if(saved){
  Method own=class_getInstanceMethod(type,selector);if(method_getImplementation(own)!=hook)method_setImplementation(own,hook);[rwyHookLock unlock];return YES;
 }
 if(!class_addMethod(type,selector,original,method_getTypeEncoding(inherited))){}
 Method own=class_getInstanceMethod(type,selector);if(!own){[rwyHookLock unlock];return NO;}
 originals[key]=[NSValue valueWithPointer:original];methods[key]=[NSValue valueWithPointer:own];method_setImplementation(own,hook);[rwyHookLock unlock];return YES;
}
static BOOL rwyDeclaresMethod(Class type,SEL selector){
 unsigned count=0;Method*methods=class_copyMethodList(type,&count);BOOL found=NO;
 for(unsigned i=0;i<count;i++)if(method_getName(methods[i])==selector){found=YES;break;}
 free(methods);return found;
}
static BOOL rwyAncestorHasHook(Class type,SEL selector,IMP hook,NSMutableDictionary*methods){
 [rwyHookLock lock];BOOL found=NO;
 for(Class parent=class_getSuperclass(type);parent;parent=class_getSuperclass(parent)){
  if(methods[rwyHookKey(parent,selector)]){found=YES;break;}
  Method inherited=class_getInstanceMethod(parent,selector);if(inherited&&method_getImplementation(inherited)==hook){found=YES;break;}
 }
 [rwyHookLock unlock];return found;
}
static uint32_t rwyFrameFormat(MTLPixelFormat format,uint32_t*flags,OSType*surfaceFormat){
 if(!flags||!surfaceFormat)return 0;*flags=0;
 switch(format){
  case MTLPixelFormatBGRA8Unorm:*surfaceFormat=(OSType)'BGRA';return RHG_FRAME_FORMAT_BGRA8;
  case MTLPixelFormatBGRA8Unorm_sRGB:*surfaceFormat=(OSType)'BGRA';*flags|=RHG_FRAME_FLAG_SRGB;return RHG_FRAME_FORMAT_BGRA8;
  case MTLPixelFormatRGBA8Unorm:*surfaceFormat=(OSType)'RGBA';return RHG_FRAME_FORMAT_RGBA8;
  case MTLPixelFormatRGBA8Unorm_sRGB:*surfaceFormat=(OSType)'RGBA';*flags|=RHG_FRAME_FLAG_SRGB;return RHG_FRAME_FORMAT_RGBA8;
  default:return 0;
 }
}
static void rwyReleaseFrameSlot(RWYFrameSlot*slot){
 if(!slot)return;@synchronized(rwyFrameSlots){[rwyFrameSlots removeObjectIdenticalTo:slot];}
}
static int rwySendFrameSlotOnce(RWYFrameSlot*slot){
 IOSurfaceRef surface=(__bridge IOSurfaceRef)slot.surfaceObject;mach_port_t surfacePort=surface?IOSurfaceCreateMachPort(surface):MACH_PORT_NULL;
 if(!surfacePort)return RHG_UNSUPPORTED;
 pthread_mutex_lock(&rwyRPC);
 mach_port_t replyPort=MACH_PORT_NULL;
 /* frameClosing prevents new reservations. Existing frame slots still have to
  * complete their authenticated RPC before a normal primary-window close. */
 if(atomic_load(&rwyStopped)||rwySequence==UINT64_MAX||mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&replyPort)!=KERN_SUCCESS){pthread_mutex_unlock(&rwyRPC);mach_port_deallocate(mach_task_self(),surfacePort);return RHG_STOPPED;}
 const uint64_t sequence=++rwySequence;RHGWineFrameRequest request={0};
 /* Frame requests use a fresh reply port. A timed-out ACK is destroyed with
  * that port and can never become the reply to a later metadata/input RPC. */
 request.h=(mach_msg_header_t){.msgh_bits=MACH_MSGH_BITS_COMPLEX|MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE),.msgh_size=sizeof request,.msgh_remote_port=rwyPeer,.msgh_local_port=replyPort};
 request.body.msgh_descriptor_count=1;request.port=(mach_msg_port_descriptor_t){.name=surfacePort,.disposition=MACH_MSG_TYPE_MOVE_SEND,.type=MACH_MSG_PORT_DESCRIPTOR};
 request.magic=RHG_MAGIC;request.version=RHG_VERSION;request.op=RHG_WINE_FRAME_HANDOFF;request.sessionVersion=RHG_WINE_SESSION_VERSION;request.requestID=sequence;memcpy(request.nonce,rwyNonce,sizeof rwyNonce);
 request.windowID=slot.windowID;request.generation=slot.generation;request.frameID=slot.frameID;request.deviceRegistryID=slot.deviceRegistryID;
 request.contextID=slot.contextID;request.width=slot.width;request.height=slot.height;request.pixelFormat=slot.pixelFormat;request.flags=slot.flags;request.bytesPerRow=slot.bytesPerRow;
 const char*name=slot.colorSpaceName.UTF8String?:"";strncpy(request.colorSpaceName,name,sizeof request.colorSpaceName-1);
 kern_return_t result=mach_msg(&request.h,MACH_SEND_MSG|MACH_SEND_TIMEOUT,sizeof request,0,MACH_PORT_NULL,250,MACH_PORT_NULL);
 if(result){mach_port_deallocate(mach_task_self(),surfacePort);request.port.name=MACH_PORT_NULL;(void)mach_port_mod_refs(mach_task_self(),replyPort,MACH_PORT_RIGHT_RECEIVE,-1);pthread_mutex_unlock(&rwyRPC);return RHG_BUSY;}
 RHGReplyReceive incoming={0};result=mach_msg(&incoming.message.h,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,sizeof incoming,replyPort,250,MACH_PORT_NULL);
 const BOOL valid=!result&&rwyReply(&incoming.message,RHG_WINE_FRAME_HANDOFF,sequence);
 const uint32_t status=valid?incoming.message.status:RHG_BUSY;
 if(!valid&&!result)mach_msg_destroy(&incoming.message.h);
 (void)mach_port_mod_refs(mach_task_self(),replyPort,MACH_PORT_RIGHT_RECEIVE,-1);pthread_mutex_unlock(&rwyRPC);return valid?(int)status:RHG_BUSY;
}
static void rwySendFrameReservation(RWYFrameReservation*reservation){
 RWYFrameSlot*slot=reservation.slot;if(!slot)return;
 if(slot.frameID<=rwyLastAcknowledgedFrameID){
  /* Independent Metal queues can complete producer buffers out of commit
   * order. This older completed IOSurface was never sent to the host, so it is
   * safe to release locally rather than present stale content or report loss. */
  atomic_fetch_add(&rwyFrameDropped,1);rwyReleaseFrameSlot(slot);reservation.slot=nil;return;
 }
 const double deadline=CACurrentMediaTime()+2.0;
 while(!atomic_load(&rwyStopped)&&CACurrentMediaTime()<deadline){
  int status=rwySendFrameSlotOnce(slot);
  if(status==RHG_OK){rwyLastAcknowledgedFrameID=slot.frameID;rwyReleaseFrameSlot(slot);reservation.slot=nil;reservation.sourceTexture=nil;reservation.sourceDrawable=nil;return;}
  if(status!=RHG_BUSY){rwyReleaseFrameSlot(slot);rwyStop();}
  usleep(5000);
 }
 /* Never recycle a frame whose receiver copy/ACK is uncertain. Keep the slot
  * quarantined until process exit, then fail the explicit external route. */
 atomic_store(&rwyFrameClosing,true);rwyStop();
}
static RWYFrameReservation*rwyEncodeExternalFrameAtCommit(id command,id<CAMetalDrawable>drawable){
 if(!rwyExternalOutputActive||atomic_load(&rwyFrameClosing)||atomic_load(&rwyStopped)||!drawable)return nil;
 __block RWYWindow*window=nil;uint64_t windowID=0,generation=0,deviceRegistryID=0;uint32_t contextID=0;
 @synchronized([CAMetalLayer class]){window=[rwyLayers objectForKey:drawable.layer];if(window&&!window.closed){windowID=window->state.hwnd;generation=window->state.generation;contextID=window->state.context_id;deviceRegistryID=window->state.device_registry_id;}}
 if(!window||!windowID||windowID!=rwyExternalPrimaryWindow||window.closed)return nil;
 id<MTLTexture>source=drawable.texture;CAMetalLayer*layer=drawable.layer;
 if(!source||layer.framebufferOnly||source.device.registryID!=deviceRegistryID||layer.wantsExtendedDynamicRangeContent||
    !source.width||!source.height||source.width>8192||source.height>8192||(uint64_t)source.width*source.height>33554432){rwyStop();}
 uint32_t flags=0;OSType surfaceFormat=0;uint32_t format=rwyFrameFormat(source.pixelFormat,&flags,&surfaceFormat);
 if(!format){fprintf(stderr,"{\"type\":\"wine-external-frame\",\"status\":\"unsupported-pixel-format\",\"format\":%u}\n",(unsigned)source.pixelFormat);rwyStop();}
 @synchronized(rwyFrameSlots){if(rwyFrameSlots.count>=2){uint64_t dropped=atomic_fetch_add(&rwyFrameDropped,1)+1;if(dropped==1||dropped%120==0)fprintf(stderr,"{\"type\":\"wine-external-frame\",\"state\":\"bounded-drop\",\"count\":%llu}\n",(unsigned long long)dropped);return nil;}if(rwyFrameSequence==UINT64_MAX)rwyStop();}
 const uint64_t tightRowBytes=(uint64_t)source.width*4,rowBytes=(tightRowBytes+63u)&~UINT64_C(63),allocSize=rowBytes*source.height;
 if(rowBytes>UINT32_MAX||allocSize>64u*1024u*1024u)rwyStop();
 NSDictionary*properties=@{(__bridge id)kIOSurfaceWidth:@(source.width),(__bridge id)kIOSurfaceHeight:@(source.height),
  (__bridge id)kIOSurfaceBytesPerElement:@4,(__bridge id)kIOSurfaceBytesPerRow:@(rowBytes),
  (__bridge id)kIOSurfaceAllocSize:@(allocSize),(__bridge id)kIOSurfacePixelFormat:@(surfaceFormat)};
 IOSurfaceRef surface=IOSurfaceCreate((__bridge CFDictionaryRef)properties);if(!surface)rwyStop();
 if(IOSurfaceGetAllocSize(surface)>64u*1024u*1024u){CFRelease(surface);rwyStop();}
 MTLTextureDescriptor*descriptor=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:source.pixelFormat width:source.width height:source.height mipmapped:NO];
 descriptor.storageMode=MTLStorageModeShared;descriptor.usage=MTLTextureUsageShaderRead;
 id<MTLTexture>destination=[source.device newTextureWithDescriptor:descriptor iosurface:surface plane:0];
 if(!destination){CFRelease(surface);rwyStop();}
 RWYFrameSlot*slot=[RWYFrameSlot new];slot.surfaceObject=(__bridge_transfer id)surface;slot.texture=destination;
 RWYFrameReservation*reservation=[RWYFrameReservation new];reservation.slot=slot;reservation.sourceTexture=source;reservation.sourceDrawable=drawable;
 @synchronized(rwyFrameSlots){
  if(atomic_load(&rwyFrameClosing)){reservation.slot=nil;return nil;}
  /* Another command buffer can reserve both bounded slots after the first
   * capacity check and before this surface is inserted. This reservation has
   * no frame ID and was never admitted, so discard it instead of terminating
   * the Wine process. */
  if(rwyFrameSlots.count>=2){
   uint64_t dropped=atomic_fetch_add(&rwyFrameDropped,1)+1;
   reservation.completed=YES;reservation.slot=nil;reservation.sourceTexture=nil;reservation.sourceDrawable=nil;
   if(dropped==1||dropped%120==0)fprintf(stderr,"{\"type\":\"wine-external-frame\",\"state\":\"unadmitted-capacity-race-drop\",\"count\":%llu}\n",(unsigned long long)dropped);
   return nil;
  }
  if(rwyFrameSequence==UINT64_MAX)rwyStop();slot.frameID=++rwyFrameSequence;[rwyFrameSlots addObject:slot];
 }
 slot.windowID=windowID;slot.generation=generation;slot.contextID=contextID;
 slot.deviceRegistryID=source.device.registryID;slot.width=(uint32_t)source.width;slot.height=(uint32_t)source.height;
 slot.bytesPerRow=(uint32_t)IOSurfaceGetBytesPerRow((__bridge IOSurfaceRef)slot.surfaceObject);slot.pixelFormat=format;slot.flags=flags;
 CGColorSpaceRef color=layer.colorspace;CFStringRef colorName=color?CGColorSpaceCopyName(color):NULL;
 if(colorName){slot.colorSpaceName=(__bridge_transfer NSString*)colorName;}
 id<MTLBlitCommandEncoder>blit=[command blitCommandEncoder];if(!blit){rwyReleaseFrameSlot(slot);reservation.completed=YES;reservation.slot=nil;rwyStop();}
 [blit copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(source.width,source.height,1)
   toTexture:destination destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];[blit endEncoding];
 [command addCompletedHandler:^(id<MTLCommandBuffer>completed){
  if(completed.status!=MTLCommandBufferStatusCompleted){atomic_store(&rwyFrameClosing,true);rwyStop();}
  slot.completed=YES;reservation.completed=YES;reservation.sourceTexture=nil;reservation.sourceDrawable=nil;
  dispatch_async(rwyFrameWorker,^{rwySendFrameReservation(reservation);});
 }];return reservation;
}
static void rwyRecordFramePresent(id command,id<CAMetalDrawable>drawable){
 if(!rwyExternalOutputActive||atomic_load(&rwyFrameClosing)||!drawable)return;
 __block BOOL selected=NO;@synchronized([CAMetalLayer class]){RWYWindow*w=[rwyLayers objectForKey:drawable.layer];selected=w&&!w.closed&&w->state.hwnd==rwyExternalPrimaryWindow;}
 if(!selected)return;
 @synchronized(command){
  NSMutableArray*items=objc_getAssociatedObject(command,&rwyFramePresentIntentsKey);
  for(id<CAMetalDrawable>item in items)if(item==drawable)return;
  if(!items){items=[NSMutableArray new];objc_setAssociatedObject(command,&rwyFramePresentIntentsKey,items,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
  /* This is an intent only. No IOSurface is allocated and no GPU copy is
   * encoded until commit, after the renderer has finished all later encoders. */
  if(items.count<2)[items addObject:drawable];
 }
}
static void rwyPresent0(id object,SEL selector,id drawable){rwyRecordFramePresent(object,drawable);IMP native=rwyHookOriginal(object,selector,rwyBufferOriginals);if(native)((void(*)(id,SEL,id))native)(object,selector,drawable);}
static void rwyPresentTimed(id object,SEL selector,id drawable,double value){rwyRecordFramePresent(object,drawable);IMP native=rwyHookOriginal(object,selector,rwyBufferOriginals);if(native)((void(*)(id,SEL,id,double))native)(object,selector,drawable,value);}
static void rwyCommit(id object,SEL selector){
 IMP native=rwyHookOriginal(object,selector,rwyBufferOriginals);if(!native){if(rwyExternalOutputActive)rwyStop();return;}
 @synchronized(object){
  NSArray<id<CAMetalDrawable>>*intents=[objc_getAssociatedObject(object,&rwyFramePresentIntentsKey) copy];
  objc_setAssociatedObject(object,&rwyFramePresentIntentsKey,nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  NSMutableArray<RWYFrameReservation*>*reservations=[NSMutableArray new];
  if(rwyExternalOutputActive)for(id<CAMetalDrawable>drawable in intents){RWYFrameReservation*reservation=rwyEncodeExternalFrameAtCommit(object,drawable);if(reservation)[reservations addObject:reservation];}
  ((void(*)(id,SEL))native)(object,selector);
  /* commit() has now been forwarded. If completion never arrives, global
   * slot ownership remains quarantined until process exit. */
  for(RWYFrameReservation*reservation in reservations)reservation.submitted=YES;
 }
}
static void rwyInstallBuffer(id buffer){
 SEL selectors[]={@selector(presentDrawable:),@selector(presentDrawable:atTime:),@selector(presentDrawable:afterMinimumDuration:),@selector(commit)};
 IMP hooks[]={(IMP)rwyPresent0,(IMP)rwyPresentTimed,(IMP)rwyPresentTimed,(IMP)rwyCommit};Class type=object_getClass(buffer);
 for(unsigned i=0;i<4;i++){
  Method method=class_getInstanceMethod(type,selectors[i]);if(!method)continue;
  if(method_getImplementation(method)!=hooks[i]&&rwyAncestorHasHook(type,selectors[i],hooks[i],rwyBufferMethods))continue;
  (void)rwyInstallMethod(type,selectors[i],hooks[i],rwyBufferOriginals,rwyBufferMethods);
 }
}
static id rwyQueueBuffer0(id object,SEL selector){IMP native=rwyHookOriginal(object,selector,rwyQueueOriginals);id buffer=native?((id(*)(id,SEL))native)(object,selector):nil;if(buffer)rwyInstallBuffer(buffer);return buffer;}
static id rwyQueueBufferDescriptor(id object,SEL selector,id descriptor){IMP native=rwyHookOriginal(object,selector,rwyQueueOriginals);id buffer=native?((id(*)(id,SEL,id))native)(object,selector,descriptor):nil;if(buffer)rwyInstallBuffer(buffer);return buffer;}
static id rwyQueueBufferUnretained(id object,SEL selector){IMP native=rwyHookOriginal(object,selector,rwyQueueOriginals);id buffer=native?((id(*)(id,SEL))native)(object,selector):nil;if(buffer)rwyInstallBuffer(buffer);return buffer;}
static BOOL rwyInstallQueueHooks(void){
 /* objc_getClassList can report a larger count on its second call if another
  * image loads concurrently. Retry the bounded allocation rather than trusting
  * that second count as the allocated array length. 65,536 classes is a
  * deliberate memory cap (about 512 KiB of Class pointers) above this process's
  * normal ObjC runtime inventory; exhaustion rejects external-only setup. */
 Class __unsafe_unretained*types=NULL;int count=0;
 for(unsigned attempt=0;attempt<3&&!types;attempt++){
  int capacity=objc_getClassList(NULL,0);if(capacity<=0||capacity>65536)return NO;
  Class __unsafe_unretained*candidate=(Class __unsafe_unretained*)calloc((size_t)capacity,sizeof(Class));if(!candidate)return NO;
  int actual=objc_getClassList(candidate,capacity);
  if(actual>=0&&actual<=capacity){types=candidate;count=actual;}
  else free(candidate);
 }
 if(!types)return NO;
 SEL selectors[]={@selector(commandBuffer),@selector(commandBufferWithDescriptor:),@selector(commandBufferWithUnretainedReferences)};
 IMP hooks[]={(IMP)rwyQueueBuffer0,(IMP)rwyQueueBufferDescriptor,(IMP)rwyQueueBufferUnretained};
 unsigned installed=0;
 for(int c=0;c<count;c++){Class type=types[c];if(!class_conformsToProtocol(type,@protocol(MTLCommandQueue)))continue;
  for(unsigned i=0;i<3;i++)if(rwyDeclaresMethod(type,selectors[i])&&!rwyAncestorHasHook(type,selectors[i],hooks[i],rwyQueueMethods)&&rwyInstallMethod(type,selectors[i],hooks[i],rwyQueueOriginals,rwyQueueMethods))installed++;
 }
 free(types);return installed>0;
}
static BOOL rwyExchange(void*bytes,size_t length,uint32_t op,RHGReply*out){
 if(atomic_load(&rwyStopped))return NO;
 pthread_mutex_lock(&rwyRPC);if(rwySequence==UINT64_MAX){pthread_mutex_unlock(&rwyRPC);rwyStop();return NO;}
 uint64_t sequence=++rwySequence;RHGRequest prefix={0};uint32_t reserved=0;memcpy(&reserved,(char*)bytes+offsetof(RHGRequest,reserved),sizeof reserved);
 prefix.h=(mach_msg_header_t){.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE),.msgh_size=(mach_msg_size_t)length,.msgh_remote_port=rwyPeer,.msgh_local_port=rwyReceive};
 prefix.magic=RHG_MAGIC;prefix.version=RHG_VERSION;prefix.op=op;prefix.reserved=reserved;prefix.requestID=sequence;memcpy(prefix.nonce,rwyNonce,sizeof rwyNonce);memcpy(bytes,&prefix,offsetof(RHGRequest,frameID));
 kern_return_t result=mach_msg((mach_msg_header_t*)bytes,MACH_SEND_MSG|MACH_SEND_TIMEOUT,(mach_msg_size_t)length,0,MACH_PORT_NULL,3000,MACH_PORT_NULL);
 RHGReplyReceive incoming={0};if(!result)result=mach_msg(&incoming.message.h,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,sizeof incoming,rwyReceive,3000,MACH_PORT_NULL);
 BOOL valid=!result&&rwyReply(&incoming.message,op,sequence);
 if(valid){if(incoming.message.status==RHG_OK)rwyMetadata=incoming.message;if(out)*out=incoming.message;}else if(!result)mach_msg_destroy(&incoming.message.h);
 uint32_t status=valid?incoming.message.status:RHG_REJECTED;pthread_mutex_unlock(&rwyRPC);
 if(!valid||status!=RHG_OK)fprintf(stderr,"{\"type\":\"wine-window-session-rpc\",\"op\":%u,\"status\":%u,\"transport\":%d,\"validReply\":%s}\n",op,status,result,valid?"true":"false");
 if(!valid)rwyStop();return valid&&status==RHG_OK;
}
static BOOL rwySend(RHGWineRequest q,RHGReply*out){q.sessionVersion=RHG_WINE_SESSION_VERSION;return rwyExchange(&q,sizeof q,q.op,out);}
static BOOL rwyLegacy(uint32_t op,RHGRequest q,RHGReply*out){return rwyExchange(&q,sizeof q,op,out);}
static void rwyRestore(void){
 @synchronized([CAMetalLayer class]){for(NSValue*key in rwyMethods){Method m=[rwyMethods[key]pointerValue];IMP original=[rwyOriginal[key]pointerValue];if(m&&original&&method_getImplementation(m)==(IMP)rwyNext)method_setImplementation(m,original);}atomic_store(&rwyObserving,false);}
}
static IMP rwyNative(CAMetalLayer*layer){
 Class c=object_getClass(layer);uintptr_t fast=atomic_load(&rwyFastClass);IMP native=(IMP)atomic_load(&rwyFastNative);if((uintptr_t)c==fast&&fast==atomic_load(&rwyFastClass))return native;
 @synchronized([CAMetalLayer class]){return [rwyOriginal[[NSValue valueWithPointer:(__bridge void*)c]]pointerValue];}
}
static void rwyReady(uint64_t hwnd,uint64_t generation,uint32_t context){
 RWYWindow*w=rwyWindows[@(hwnd)];if(!w||w.closed||w->state.generation!=generation||w->state.context_id!=context)return;
 if(!rwySend((RHGWineRequest){.op=RHG_WINE_WINDOW_PRESENTED,.windowID=hwnd,.generation=generation,.contextID=context},NULL)){if(rwyExternalOutputActive)rwyStop();return;}
 w.presented=YES;
 fprintf(stderr,"{\"type\":\"wine-window-session\",\"stage\":\"%s\"}\n",w->state.kind==RWH_WINDOW_BITMAP?"bitmap-ready":"metal-ready");
 if(w->state.kind==RWH_WINDOW_METAL&&!rwyPendingMetal())rwyRestore();
}
static id rwyNext(CAMetalLayer*layer,SEL selector){
 BOOL trace=rwyTraceFirstNextForLayer(layer);IMP original=rwyNative(layer);
 if(trace)rwyTraceLayer(&rwyNextDiagnosticEvents,16,"rwyNext-entry",original?"native-implementation-present":"native-implementation-missing",layer);
 if(!original){if(trace)rwyTraceLayer(&rwyNextDiagnosticEvents,16,"rwyNext-native-result","nil-no-native-implementation",layer);return nil;}
 id<CAMetalDrawable>d=((id(*)(id,SEL))original)(layer,selector);
 if(trace)rwyTraceLayer(&rwyNextDiagnosticEvents,16,"rwyNext-native-result",d?"non-nil":"nil",layer);
 if(!d||!atomic_load(&rwyObserving)||!atomic_load(&rwyInitialized)||atomic_load(&rwyStopped))return d;
 /* In external-only mode a drawable acquisition is not frame evidence. Only
  * the producer command-buffer completion plus sink ACK admits the first
  * frame; do not wait for local presentedTime or an on-glass callback. */
 if(rwyExternalOutputRequested)return d;
 __block RWYWindow*w;__block unsigned slot=3;__block uint64_t registration=0,epoch=0;
 @synchronized([CAMetalLayer class]){
  w=[rwyLayers objectForKey:layer];if(!w||w.closed||w.presented)return d;
  if(!w.observed++)fprintf(stderr,"{\"type\":\"wine-window-session\",\"stage\":\"first-drawable-observed\"}\n");
  for(unsigned i=0;i<3;i++){id current=w->candidates[i];if(current==d)return d;if(!current&&slot==3)slot=i;}
  if(slot==3||rwyRegistration==UINT64_MAX)return d;
  registration=++rwyRegistration;w->candidates[slot]=d;w->registrations[slot]=registration;epoch=w.epoch;
 }
 __weak RWYWindow*weak=w;
 [d addPresentedHandler:^(id<MTLDrawable>presented){
  double time=presented.presentedTime;RWYWindow*current=weak;if(!current)return;
  @synchronized([CAMetalLayer class]){if(current.closed||current.presented||current.epoch!=epoch||current->registrations[slot]!=registration)return;current->candidates[slot]=nil;current->registrations[slot]=0;}
  if(!isfinite(time)||time<=0)return;
  dispatch_async(dispatch_get_main_queue(),^{if(!current.closed&&!current.presented&&current.epoch==epoch)rwyReady(current->state.hwnd,current->state.generation,current->state.context_id);});
 }];return d;
}
static int rwyPrepare(void*pointer){
 if(!NSThread.isMainThread){rwyTraceLayer(&rwyPrepareDiagnosticEvents,32,"rwyPrepare-failed","not-main-thread",(__bridge CAMetalLayer*)pointer);return 0;}
 rwySetup();CAMetalLayer*layer=(__bridge CAMetalLayer*)pointer;if(![layer isKindOfClass:CAMetalLayer.class]){rwyTraceLayer(&rwyPrepareDiagnosticEvents,32,"rwyPrepare-failed","not-cametallayer",layer);return 0;}
 const char*external=getenv("READY_APPLE_EXTERNAL_OUTPUT");rwyExternalOutputRequested=external&&!strcmp(external,"1");
 rwyTraceLayer(&rwyPrepareDiagnosticEvents,32,"rwyPrepare-entry",rwyExternalOutputRequested?"external-only":"normal",layer);
 if(rwyExternalOutputRequested){
  /* External-only capture changes the actual Wine CAMetalLayer before its
   * first drawable. The copy source must be sample/blit readable; if the
   * driver refuses the change, startup fails closed with no local fallback. */
  if(layer.framebufferOnly)layer.framebufferOnly=NO;
  if(layer.framebufferOnly){rwyTraceLayer(&rwyPrepareDiagnosticEvents,32,"rwyPrepare-failed","framebufferOnly-remains-true",layer);return 0;}
  if(layer.wantsExtendedDynamicRangeContent){rwyTraceLayer(&rwyPrepareDiagnosticEvents,32,"rwyPrepare-failed","extended-dynamic-range-enabled",layer);return 0;}
  if(!rwyInstallQueueHooks()){rwyTraceLayer(&rwyPrepareDiagnosticEvents,32,"rwyPrepare-failed","queue-hooks-unavailable",layer);return 0;}
  rwyTraceLayer(&rwyPrepareDiagnosticEvents,32,"rwyPrepare-queue-hooks","installed",layer);
 }
 if(rwyLiveOverlay)layer.framebufferOnly=NO;
 @synchronized([CAMetalLayer class]){
  RWYWindow*known=[rwyLayers objectForKey:layer];if(known.presented){rwyTraceLayer(&rwyPrepareDiagnosticEvents,32,"rwyPrepare-existing","already-presented",layer);return 1;}
  [rwyPrepared addObject:layer];
  Class c=object_getClass(layer);NSValue*key=[NSValue valueWithPointer:(__bridge void*)c];Method inherited=class_getInstanceMethod(c,@selector(nextDrawable));if(!inherited){rwyTraceLayer(&rwyPrepareDiagnosticEvents,32,"rwyPrepare-failed","missing-next-method",layer);return 0;}
  IMP original=method_getImplementation(inherited);if(original==(IMP)rwyNext){original=NULL;for(Class parent=c;parent&&!original;parent=class_getSuperclass(parent))original=[rwyOriginal[[NSValue valueWithPointer:(__bridge void*)parent]]pointerValue];}if(!original){rwyTraceLayer(&rwyPrepareDiagnosticEvents,32,"rwyPrepare-failed","missing-native-next-implementation",layer);return 0;}
  class_addMethod(c,@selector(nextDrawable),original,method_getTypeEncoding(inherited));Method own=class_getInstanceMethod(c,@selector(nextDrawable));if(!own){rwyTraceLayer(&rwyPrepareDiagnosticEvents,32,"rwyPrepare-failed","missing-own-next-method",layer);return 0;}
  rwyOriginal[key]=[NSValue valueWithPointer:original];rwyMethods[key]=[NSValue valueWithPointer:own];atomic_store(&rwyFastClass,0);atomic_store(&rwyFastNative,(uintptr_t)original);atomic_store(&rwyFastClass,(uintptr_t)c);atomic_store(&rwyObserving,true);method_setImplementation(own,(IMP)rwyNext);
 }rwyTraceLayer(&rwyPrepareDiagnosticEvents,32,"rwyPrepare-ready","native-next-hook-installed",layer);return 1;
}
#include "ReadyWineOverlay.inc"
static void rwyDeliver(RHGInput input,uint64_t hwnd,BOOL associated){
 if(input.type==RHG_OVERLAY_STATE||input.type==RHG_OVERLAY_ANIMATE){if(input.type==RHG_OVERLAY_STATE)rwyOverlayOpen=input.keyCode!=0;if(rwyLiveOverlay)rwyBlurInput(input,hwnd);return;}
 if(input.type==RHG_FOCUS&&input.keyCode>3){rwyStop();return;}
 if(input.type==RHG_FOCUS&&input.keyCode>=2&&(!rwyInputGate||(input.keyCode==3&&!rwyLiveOverlay))){rwyStop();return;}
 if(input.type<RHG_KEY_DOWN||input.type>RHG_FOCUS||input.keyCode>65535||input.charactersLength>sizeof input.characters||!isfinite(input.x)||!isfinite(input.y)||!isfinite(input.deltaX)||!isfinite(input.deltaY))return;
 struct rwh_input e={.size=sizeof e,.version=READY_WINE_HOSTED_ABI,.type=input.type,.flags=(associated?0:RWH_INPUT_RELATIVE)|((rwyLiveOverlay&&input.type==RHG_FOCUS&&(input.keyCode==2||(input.keyCode==1&&rwyOverlayOpen)))?RWH_INPUT_HOLD:0),.sequence=++rwyInputSequence,.modifiers=input.modifiers,.key_code=input.keyCode,.button=input.button,.repeat=input.repeat,.characters_length=input.charactersLength,.timestamp=input.timestamp,.x=input.x,.y=input.y,.delta_x=input.deltaX,.delta_y=input.deltaY,.scroll_x=input.scrollingDeltaX,.scroll_y=input.scrollingDeltaY};
 memcpy(e.characters,input.characters,sizeof e.characters);e.scroll_precise=input.scrollPrecise;e.scroll_inverted=input.scrollInverted;e.scroll_phase=input.scrollPhase;e.scroll_momentum_phase=input.scrollMomentumPhase;e.scroll_cg_phase=input.scrollCGPhase;e.scroll_cg_momentum_phase=input.scrollCGMomentumPhase;e.scroll_line_x=input.scrollLineX;e.scroll_line_y=input.scrollLineY;e.scroll_point_x=input.scrollPointX;e.scroll_point_y=input.scrollPointY;e.scroll_fixed_x=input.scrollFixedX;e.scroll_fixed_y=input.scrollFixedY;
 if(!rwyCallbacks.deliver_input(hwnd,&e,rwyUser))rwyStop();
 if(input.type==RHG_FOCUS&&(input.keyCode==1||input.keyCode==3)&&input.button==1&&input.modifiers)(void)rwyLegacy(RHG_POINTER_RESTORE,(RHGRequest){.frameID=input.modifiers},NULL);
}
static int rwyInitialize(const struct rwh_process_info*p,const struct rwh_driver_callbacks*c,void*user){
 if(!NSThread.isMainThread||!p||!c||p->size!=sizeof(*p)||p->version!=READY_WINE_HOSTED_ABI||p->native_pid!=(uint32_t)getpid()||!p->windows_pid||!p->primary_hwnd||!p->pe_image||!p->pe_image_chars||p->pe_image_chars>32767||c->size!=sizeof(*c)||c->version!=READY_WINE_HOSTED_ABI||!c->deliver_input||!c->apply_geometry||atomic_load(&rwyInitialized))return 0;
 const char*mode=getenv("READY_WINE_HOSTED_WINDOWS"),*service=getenv("READY_HOSTED_GAME_SERVICE"),*nonce=getenv("READY_HOSTED_GAME_NONCE");
 const char*externalEnv=getenv("READY_APPLE_EXTERNAL_OUTPUT");BOOL externalRequested=externalEnv&&!strcmp(externalEnv,"1");
 if(!(p->reserved&1)||(p->reserved&~15u)||(((p->reserved&8)!=0)!=externalRequested)||((p->reserved&4)&&!(p->reserved&2))||!mode||strcmp(mode,"1")||!service||strncmp(service,RHG_SERVICE_PREFIX,strlen(RHG_SERVICE_PREFIX))||strnlen(service,257)>256||!nonce||strlen(nonce)!=64)return 0;
 for(unsigned i=0;i<32;i++){char a=nonce[i*2],b=nonce[i*2+1];int x=a>='0'&&a<='9'?a-'0':a>='a'&&a<='f'?a-'a'+10:-1,y=b>='0'&&b<='9'?b-'0':b>='a'&&b<='f'?b-'a'+10:-1;if(x<0||y<0)return 0;rwyNonce[i]=(uint8_t)(x*16+y);}
 rwySetup();rwyCallbacks=*c;rwyUser=user;
 if(bootstrap_look_up(bootstrap_port,service,&rwyPeer)||mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&rwyReceive))return 0;
 RHGReply hello={0};uint32_t flags=RHG_WINE_CLIENT_SOURCE_GEOMETRY|((p->reserved&2)?RHG_WINE_CLIENT_INPUT_GATE:0)|((!externalRequested&&(p->reserved&4))?RHG_WINE_CLIENT_LIVE_OVERLAY:0)|(externalRequested?RHG_WINE_CLIENT_FRAME_HANDOFF:0);
 BOOL connected=NO;for(unsigned attempt=0;attempt<3&&!connected;attempt++){
  connected=rwySend((RHGWineRequest){.op=RHG_WINE_HELLO,.windowID=p->primary_hwnd,.windowsPID=p->windows_pid,.flags=flags},&hello);
  if(!connected){if(flags&RHG_WINE_CLIENT_LIVE_OVERLAY)flags&=~RHG_WINE_CLIENT_LIVE_OVERLAY;else if(flags&RHG_WINE_CLIENT_INPUT_GATE)flags&=~RHG_WINE_CLIENT_INPUT_GATE;else break;}
 }
 if(!connected)return 0;
 rwyExternalOutputRequested=externalRequested;
 rwyExternalPrimaryWindow=externalRequested?p->primary_hwnd:0;
 rwyFrameSequence=0;rwyLastAcknowledgedFrameID=0;atomic_store(&rwyFrameDropped,0);
 rwyExternalOutputActive=externalRequested&&(hello.framesInFlight&RHG_WINE_HELLO_FRAME_HANDOFF)!=0;
 if(externalRequested&&!rwyExternalOutputActive)return 0;
 rwyLiveOverlay=(!externalRequested&&(p->reserved&4)&&(flags&RHG_WINE_CLIENT_LIVE_OVERLAY)&&(hello.framesInFlight&RHG_WINE_HELLO_LIVE_OVERLAY));
 rwyInputGate=(p->reserved&2)&&(hello.framesInFlight&RHG_WINE_HELLO_INPUT_GATE);
 rwyCursorImages=(hello.framesInFlight&RHG_WINE_HELLO_CURSOR_IMAGES)!=0;
 rwyTitles=(hello.framesInFlight&RHG_WINE_HELLO_WINDOW_TITLES)!=0;
 rwyWindowPointers=(hello.framesInFlight&RHG_WINE_HELLO_WINDOW_POINTERS)!=0;
 rwySourceGeometry=(hello.framesInFlight&RHG_WINE_HELLO_SOURCE_GEOMETRY)!=0;
 fprintf(stderr,"{\"type\":\"wine-window-session\",\"stage\":\"geometry-negotiated\",\"sourceGeometry\":%s}\n",rwySourceGeometry?"true":"false");
 atomic_store(&rwyInitialized,true);
 fprintf(stderr,"{\"type\":\"wine-window-session\",\"stage\":\"authenticated\"}\n");
 dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE,0),^{while(!atomic_load(&rwyStopped)){@autoreleasepool{
  RHGReply reply={0};if(!rwySend((RHGWineRequest){.op=RHG_WINE_POLL},&reply))rwyStop();
  if(reply.frameID){dispatch_async(dispatch_get_main_queue(),^{RWYWindow*w=rwyWindows[@(reply.frameID)];if(!w||w.closed||w->state.generation!=reply.configurationGeneration)return;
   if(!rwySourceGeometry&&w->state.kind==RWH_WINDOW_METAL){struct rwh_geometry g={.size=sizeof g,.version=READY_WINE_HOSTED_ABI,.width=reply.logicalWidth,.height=reply.logicalHeight,.contents_scale=reply.backingScale};if(fabs(w->state.width-g.width)>.5||fabs(w->state.height-g.height)>.5)rwyCallbacks.apply_geometry(reply.frameID,&g,rwyUser);}
   for(unsigned i=0;i<reply.eventCount;i++)rwyDeliver(reply.events[i],reply.frameID,reply.pointerAssociated!=0);
  });}usleep(reply.frameID?8000:100000);
 }}});return 1;
}
static int rwyUpdate(const struct rwh_session_window*s){
 if(!NSThread.isMainThread||!atomic_load(&rwyInitialized)||!s||s->size!=sizeof(*s)||s->version!=RWH_WINDOW_SESSION_ABI||!s->hwnd||!s->generation)return 0;
 RWYWindow*w=rwyWindows[@(s->hwnd)];if(!w){if(rwyWindows.count>=64)return 0;w=[RWYWindow new];rwyWindows[@(s->hwnd)]=w;}
 if(w->state.generation&&w->state.generation!=s->generation)return 0;
 if(s->kind==RWH_WINDOW_METAL){pthread_mutex_lock(&rwyRPC);uint64_t device=rwyMetadata.deviceRegistryID;pthread_mutex_unlock(&rwyRPC);CAMetalLayer*layer=(__bridge CAMetalLayer*)s->metal_layer;if(![layer isKindOfClass:CAMetalLayer.class]||layer.device.registryID!=s->device_registry_id||s->device_registry_id!=device)return 0;
  @synchronized([CAMetalLayer class]){if(w.layer!=layer||w->state.context_id!=s->context_id){w.layer=layer;w.presented=NO;w.epoch++;w.observed=0;memset(w->registrations,0,sizeof w->registrations);for(unsigned i=0;i<3;i++)w->candidates[i]=nil;[rwyLayers setObject:w forKey:layer];fprintf(stderr,"{\"type\":\"wine-window-session\",\"stage\":\"metal-layer-registered\"}\n");}}
  if(!w.presented&&!rwyPrepare(s->metal_layer))return 0;
 }
 @synchronized([CAMetalLayer class]){w->state=*s;}
 RHGWineRequest q={.op=RHG_WINE_WINDOW_UPDATE,.windowID=s->hwnd,.generation=s->generation,.ownerID=s->owner,.kind=s->kind,.contextID=s->context_id,.flags=s->flags,.width=s->pixel_width,.height=s->pixel_height,.pixelFormat=s->pixel_format,.deviceRegistryID=s->device_registry_id,.x=s->x,.y=s->y,.logicalWidth=s->width,.logicalHeight=s->height,.sourceWidth=s->source_width,.sourceHeight=s->source_height,.contentX=s->content_x,.contentY=s->content_y};
 return rwySend(q,NULL);
}
static BOOL rwyDrainExternalPrimaryFramesBeforeClose(void){
 /* Close admission first. Existing command-buffer completion callbacks and
  * frame RPCs run on Metal/serial-worker threads; the Ready receiver is a
  * separate process and can service its main queue while Wine's AppKit close
  * callback waits. Never hold rwyFrameSlots or rwyRPC while waiting. */
 atomic_store(&rwyFrameClosing,true);
 const double deadline=CACurrentMediaTime()+6.0;
 for(;;){
  NSUInteger pending=0;@synchronized(rwyFrameSlots){pending=rwyFrameSlots.count;}
  if(!pending){
   /* Slot removal happens after ACK. This sync only joins the worker's
    * post-ACK cleanup; it does not hold a lock the worker needs. */
   if(rwyFrameWorker)dispatch_sync(rwyFrameWorker, ^{});
   @synchronized(rwyFrameSlots){pending=rwyFrameSlots.count;}
   if(!pending){fprintf(stderr,"{\"type\":\"wine-external-frame\",\"state\":\"primary-close-drained\",\"pendingSlots\":0}\n");return YES;}
  }
  if(CACurrentMediaTime()>=deadline){fprintf(stderr,"{\"type\":\"wine-external-frame\",\"state\":\"primary-close-drain-timeout\",\"pendingSlots\":%lu}\n",(unsigned long)pending);return NO;}
  usleep(1000);
 }
}
static void rwyClosed(uint64_t hwnd,uint64_t generation){
 if(!NSThread.isMainThread)return;RWYWindow*w=rwyWindows[@(hwnd)];if(!w||w->state.generation!=generation)return;
 BOOL externalPrimary=rwyExternalOutputActive&&hwnd==rwyExternalPrimaryWindow;
 if(externalPrimary&&!rwyDrainExternalPrimaryFramesBeforeClose())rwyStop();
 rwyBlurWindowClosed(hwnd);w.closed=YES;w.epoch++;if(w.layer){[rwyPrepared removeObject:w.layer];[rwyLayers removeObjectForKey:w.layer];}
 BOOL notified=rwySend((RHGWineRequest){.op=RHG_WINE_WINDOW_CLOSED,.windowID=hwnd,.generation=generation},NULL);
 if(externalPrimary){if(!notified)rwyStop();atomic_store(&rwyExternalOutputActive,false);atomic_store(&rwyExternalPrimaryWindow,0);}
 [rwyWindows removeObjectForKey:@(hwnd)];
 if(!rwyPendingMetal())rwyRestore();
}
static int rwyPointer(uint64_t hwnd,const struct rwh_pointer_request*q,struct rwh_pointer_reply*out){
 if(!q||!out||!rwyWindows[@(hwnd)]||q->version!=READY_WINE_HOSTED_ABI)return 0;
 uint32_t op=q->kind==RWH_POINTER_ASSOCIATE?RHG_POINTER_ASSOCIATE:q->kind==RWH_POINTER_WARP?RHG_POINTER_WARP:RHG_POINTER_CURSOR;RHGReply reply={0};
 RWYWindow*w=rwyWindows[@(hwnd)];
 BOOL accepted=rwyWindowPointers?rwySend((RHGWineRequest){.op=RHG_WINE_POINTER,.windowID=hwnd,.generation=w->state.generation,.kind=op,.flags=q->action,.x=q->x,.y=q->y},&reply):rwyLegacy(op,(RHGRequest){.pointerAction=q->action,.pointerX=q->x,.pointerY=q->y},&reply);
 if(!accepted){*out=(struct rwh_pointer_reply){.size=sizeof(*out),.version=READY_WINE_HOSTED_ABI,.error=reply.pointerError?:kCGErrorInvalidOperation};return 1;}
 *out=(struct rwh_pointer_reply){.size=sizeof(*out),.version=READY_WINE_HOSTED_ABI,.error=reply.pointerError,.captured=reply.pointerCaptured,.associated=reply.pointerAssociated,.hide_count=reply.pointerHideCount,.hidden_until_move=reply.pointerHiddenUntilMove,.x=reply.pointerX,.y=reply.pointerY};return 1;
}
static void rwyTitle(uint64_t hwnd,uint64_t generation,const char*utf8){
 if(!NSThread.isMainThread||!rwyTitles||!utf8)return;RWYWindow*w=rwyWindows[@(hwnd)];if(!w||w.closed||w->state.generation!=generation)return;
 NSString*title=[NSString stringWithUTF8String:utf8];if(!title)return;
 RHGWineTitleRequest q={.op=RHG_WINE_WINDOW_TITLE,.sessionVersion=RHG_WINE_SESSION_VERSION,.windowID=hwnd,.generation=generation};
 NSUInteger used=0;[title getBytes:q.title maxLength:sizeof(q.title)-1 usedLength:&used encoding:NSUTF8StringEncoding options:0 range:NSMakeRange(0,title.length) remainingRange:NULL];q.title[used]=0;
 (void)rwyExchange(&q,sizeof q,q.op,NULL);
}
static int rwyCursor(uint64_t hwnd,const struct rwh_cursor_image*image){
 RWYWindow*w=rwyWindows[@(hwnd)];if(!NSThread.isMainThread||!rwyCursorImages||!w||w.closed||!image||image->size!=sizeof(*image)||image->version!=READY_WINE_HOSTED_ABI||!image->rgba||!image->width||!image->height||image->width>256||image->height>256)return 0;
 NSMutableData*data=[NSMutableData dataWithLength:sizeof(RHGCursorImageRequest)+image->width*image->height*4];RHGCursorImageRequest*q=data.mutableBytes;
 *q=(RHGCursorImageRequest){.op=RHG_WINE_CURSOR_IMAGE,.sessionVersion=RHG_WINE_SESSION_VERSION,.windowID=hwnd,.generation=w->state.generation,.width=image->width,.height=image->height,.byteCount=image->width*image->height*4,.logicalWidth=image->logical_width,.logicalHeight=image->logical_height,.hotX=image->hot_x,.hotY=image->hot_y};
 if(!RHGCursorImageValid(q,data.length))return 0;memcpy(q->rgba,image->rgba,q->byteCount);return rwyExchange(q,data.length,q->op,NULL);
}
static const struct rwh_window_session_v1 session={sizeof session,RWH_WINDOW_SESSION_ABI,rwyInitialize,rwyUpdate,rwyReady,rwyClosed,rwyPrepare,rwyPointer,rwyTitle,rwyCursor};
__attribute__((visibility("default")))const struct rwh_window_session_v1*ReadyWineHostedGetWindowSessionV1(void){return &session;}
