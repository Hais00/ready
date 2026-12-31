/* SPDX-License-Identifier: GPL-3.0-only */
#include "ReadyOverlayBlurRenderer.inc"
@interface RWYBlurState:NSObject
@property(nonatomic,strong)CAMetalLayer*layer;
@property(nonatomic,strong)RHGOverlayBlurRenderer*renderer;
@property(nonatomic,strong)id<MTLCommandQueue>probeQueue;
@property(nonatomic)Class commandClass;
@property(nonatomic)uint64_t hwnd,generation;
@property(nonatomic)uint32_t context;
@property(atomic)uint64_t epoch;
@property(atomic)BOOL live,unavailable;
@property(atomic)uint64_t encoded;
@end
@implementation RWYBlurState @end
static NSRecursiveLock*rwyBlurLock;
static NSMutableDictionary<NSString*,NSValue*>*rwyBlurOriginals;
static RWYBlurState*rwyBlurState;
static char rwyBlurItemsKey,rwyBlurEpochKey;
static NSString*rwyBlurKey(Class c,SEL s){return [NSString stringWithFormat:@"%p:%s",c,sel_getName(s)];}
static void rwyBlurSetup(void){static dispatch_once_t once;dispatch_once(&once,^{rwyBlurLock=[NSRecursiveLock new];rwyBlurOriginals=[NSMutableDictionary new];});}
static IMP rwyBlurOriginal(id object,SEL selector){
 [rwyBlurLock lock];IMP result=NULL;for(Class c=object_getClass(object);c&&!result;c=class_getSuperclass(c))result=[rwyBlurOriginals[rwyBlurKey(c,selector)]pointerValue];[rwyBlurLock unlock];return result;
}
static void rwyBlurNotify(uint32_t op,RWYBlurState*s,uint64_t epoch){
 dispatch_async(dispatch_get_main_queue(),^{
  [rwyBlurLock lock];BOOL current=rwyBlurState==s&&s.live&&s.epoch==epoch;[rwyBlurLock unlock];if(!current)return;
  (void)rwySend((RHGWineRequest){.op=op,.windowID=s.hwnd,.generation=s.generation,.contextID=s.context,.ownerID=epoch},NULL);
 });
}
static void rwyBlurPresent(id object,SEL selector,id drawable);
static void rwyBlurPresentTimed(id object,SEL selector,id drawable,double value);
static void rwyBlurCommit(id object,SEL selector);
static void rwyBlurRestore(void){
 rwyBlurSetup();[rwyBlurLock lock];RWYBlurState*s=rwyBlurState;s.live=NO;
 SEL selectors[]={@selector(presentDrawable:),@selector(presentDrawable:atTime:),@selector(presentDrawable:afterMinimumDuration:),@selector(commit)};
 IMP ours[]={(IMP)rwyBlurPresent,(IMP)rwyBlurPresentTimed,(IMP)rwyBlurPresentTimed,(IMP)rwyBlurCommit};
 for(unsigned i=0;i<4&&s.commandClass;i++){Method m=class_getInstanceMethod(s.commandClass,selectors[i]);IMP original=[rwyBlurOriginals[rwyBlurKey(s.commandClass,selectors[i])]pointerValue];if(m&&original&&method_getImplementation(m)==ours[i])method_setImplementation(m,original);}
 if(s)fprintf(stderr,"{\"type\":\"wine-gpu-blur\",\"state\":\"disarmed\",\"epoch\":%llu,\"encodedFrames\":%llu}\n",(unsigned long long)s.epoch,(unsigned long long)s.encoded);
 rwyBlurState=nil;[rwyBlurLock unlock];
}
static BOOL rwyBlurArm(RWYBlurState*s){
 SEL selectors[]={@selector(presentDrawable:),@selector(presentDrawable:atTime:),@selector(presentDrawable:afterMinimumDuration:),@selector(commit)};
 IMP ours[]={(IMP)rwyBlurPresent,(IMP)rwyBlurPresentTimed,(IMP)rwyBlurPresentTimed,(IMP)rwyBlurCommit};
 [rwyBlurLock lock];rwyBlurState=s;s.live=YES;
 for(unsigned i=0;i<4;i++){
  Method m=class_getInstanceMethod(s.commandClass,selectors[i]);if(!m){[rwyBlurLock unlock];rwyBlurRestore();return NO;}
  IMP original=method_getImplementation(m);NSString*key=rwyBlurKey(s.commandClass,selectors[i]);
  IMP saved=[rwyBlurOriginals[key]pointerValue];if(saved&&original!=saved&&original!=ours[i]){[rwyBlurLock unlock];rwyBlurRestore();return NO;}
  if(!saved)rwyBlurOriginals[key]=[NSValue valueWithPointer:original];
  if(!class_addMethod(s.commandClass,selectors[i],ours[i],method_getTypeEncoding(m)))method_setImplementation(class_getInstanceMethod(s.commandClass,selectors[i]),ours[i]);
 }
 [rwyBlurLock unlock];return YES;
}
static void rwyBlurRecord(id command,id<CAMetalDrawable>drawable){
 [rwyBlurLock lock];RWYBlurState*s=rwyBlurState;[rwyBlurLock unlock];
 if(!s.live||drawable.layer!=s.layer)return;
 uint64_t epoch=s.epoch;
 if([objc_getAssociatedObject(command,&rwyBlurEpochKey)unsignedLongLongValue]!=epoch){objc_setAssociatedObject(command,&rwyBlurItemsKey,nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);objc_setAssociatedObject(command,&rwyBlurEpochKey,@(epoch),OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
 NSMutableArray*items=objc_getAssociatedObject(command,&rwyBlurItemsKey);if(!items){items=[NSMutableArray new];objc_setAssociatedObject(command,&rwyBlurItemsKey,items,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
 if(items.count<4&&![items containsObject:drawable])[items addObject:drawable];
}
static void rwyBlurPresent(id object,SEL selector,id drawable){rwyBlurRecord(object,drawable);IMP native=rwyBlurOriginal(object,selector);if(native)((void(*)(id,SEL,id))native)(object,selector,drawable);}
static void rwyBlurPresentTimed(id object,SEL selector,id drawable,double value){rwyBlurRecord(object,drawable);IMP native=rwyBlurOriginal(object,selector);if(native)((void(*)(id,SEL,id,double))native)(object,selector,drawable,value);}
static void rwyBlurCommit(id object,SEL selector){
 uint64_t epoch=[objc_getAssociatedObject(object,&rwyBlurEpochKey)unsignedLongLongValue];NSArray*items=[objc_getAssociatedObject(object,&rwyBlurItemsKey)copy];
 objc_setAssociatedObject(object,&rwyBlurItemsKey,nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);objc_setAssociatedObject(object,&rwyBlurEpochKey,nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 [rwyBlurLock lock];RWYBlurState*s=rwyBlurState;[rwyBlurLock unlock];
 if(s.live&&!s.unavailable&&epoch&&epoch>=s.renderer.minimumCommandEpoch&&epoch<=s.epoch){
  for(id<CAMetalDrawable>d in items){
   if(d.layer!=s.layer)continue;
   if(![s.renderer encodeOn:object drawable:d]){s.unavailable=YES;rwyBlurNotify(RHG_WINE_BLUR_UNAVAILABLE,s,s.epoch);continue;}
   s.encoded++;if(s.encoded==1)fprintf(stderr,"{\"type\":\"wine-gpu-blur\",\"state\":\"encoded\",\"kernel\":\"MPS-low-resolution\"}\n");
   RHGOverlayBlurAcknowledgement*ack=s.renderer.acknowledgement;
   if(ack&&epoch==ack.epoch&&ack.epoch==s.epoch&&!atomic_exchange(&ack->armed,true)){
    [d addPresentedHandler:^(id<MTLDrawable>presented){if(presented.presentedTime<=0){atomic_store(&ack->armed,false);return;}if(!atomic_exchange(&ack->sent,true))rwyBlurNotify(RHG_WINE_BLUR_READY,s,ack.epoch);}];
   }
  }
 }
 IMP native=rwyBlurOriginal(object,selector);if(native)((void(*)(id,SEL))native)(object,selector);
}
static void rwyBlurInput(RHGInput input,uint64_t hwnd){
 rwyBlurSetup();RWYWindow*w=rwyWindows[@(hwnd)];if(!w||w.closed)return;
 uint64_t epoch=input.modifiers;if(!epoch||input.keyCode>1)return;
 [rwyBlurLock lock];RWYBlurState*s=rwyBlurState;[rwyBlurLock unlock];
 if(input.type==RHG_OVERLAY_STATE){
  if(!input.keyCode){rwyBlurRestore();return;}
  if(!input.button)return;
  if(s&&(!s.renderer||!s.commandClass||s.hwnd!=hwnd||s.generation!=w->state.generation||s.context!=w->state.context_id)){rwyBlurRestore();s=nil;}
  if(!s){
   s=[RWYBlurState new];s.hwnd=hwnd;s.generation=w->state.generation;s.context=w->state.context_id;s.layer=w.layer;s.epoch=epoch;s.live=YES;
   if(s.layer&&!s.layer.framebufferOnly){s.renderer=[[RHGOverlayBlurRenderer alloc]initWithDevice:s.layer.device format:s.layer.pixelFormat];s.probeQueue=[s.layer.device newCommandQueue];s.commandClass=object_getClass([s.probeQueue commandBuffer]);}
   if(!s.renderer||!s.commandClass||!rwyBlurArm(s)){
    [rwyBlurLock lock];rwyBlurState=s;s.live=YES;[rwyBlurLock unlock];rwyBlurNotify(RHG_WINE_BLUR_UNAVAILABLE,s,epoch);return;
   }
  }
  s.epoch=epoch;[s.renderer adoptEpoch:epoch opening:YES];rwyBlurNotify(RHG_WINE_BLUR_PREPARED,s,epoch);
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW,1200*NSEC_PER_MSEC),dispatch_get_main_queue(),^{[rwyBlurLock lock];RHGOverlayBlurAcknowledgement*ack=s.renderer.acknowledgement;BOOL missing=rwyBlurState==s&&s.live&&s.epoch==epoch&&(!ack||!atomic_load(&ack->sent));[rwyBlurLock unlock];if(missing)rwyBlurNotify(RHG_WINE_BLUR_UNAVAILABLE,s,epoch);});
 }else{
  if(!s.live||epoch<s.epoch)return;
  s.epoch=epoch;[s.renderer setTimeline:(RHGOverlayTransition){input.x,input.keyCode?1:0,input.timestamp,input.deltaX} epoch:epoch];
  if(!input.keyCode){double wait=fmax(.01,input.timestamp+input.deltaX-CACurrentMediaTime()+.03);dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(wait*NSEC_PER_SEC)),dispatch_get_main_queue(),^{[rwyBlurLock lock];BOOL current=rwyBlurState==s&&s.epoch==epoch;[rwyBlurLock unlock];if(current)rwyBlurRestore();});}
 }
}
static void rwyBlurWindowClosed(uint64_t hwnd){[rwyBlurLock lock];BOOL match=rwyBlurState.hwnd==hwnd;[rwyBlurLock unlock];if(match)rwyBlurRestore();}
