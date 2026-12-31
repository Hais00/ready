/* SPDX-License-Identifier: GPL-3.0-only */
#import "RHGWineScene.h"
#import "RHGWineInput.h"
#import "ReadyCursorImage.h"
#import <libproc.h>
#import <objc/message.h>
#include <math.h>
@interface RHGWineNode:NSObject {
@public RHGWineInputQueue queue;
@public RHGVirtualPointer pointer;
}
@property(nonatomic,strong)CALayer *layer;
@property(nonatomic,copy)NSString *title;
@property(nonatomic,strong)NSCursor *cursor;
@property(nonatomic,strong)CALayer *pendingLayer;
@property(nonatomic)double sourceWidth,sourceHeight,contentX,contentY;
@property(nonatomic)CGRect frame;
@property(nonatomic)uint64_t cardOrder;
@property(nonatomic)BOOL cardShown;
@property(nonatomic,strong)CATextLayer *caption;
@property(nonatomic,strong)CALayer *shadow;
@end
@implementation RHGWineNode @end
@interface RHGWineScene(){RHGWineWindows state;}
@property(nonatomic,strong)CALayer *root,*container;
@property(nonatomic,weak)NSView*view;
@property(nonatomic,strong)NSMutableDictionary<NSString*,RHGWineNode*> *nodes;
@property(nonatomic,strong)NSMutableDictionary<NSNumber*,NSNumber*> *versions;
@property(nonatomic,strong)NSMutableSet<NSNumber*>*sourceGeometryPeers;
@property(nonatomic,strong)NSMutableSet<NSNumber*>*inputGatePeers;
@property(nonatomic,strong)NSMutableSet<NSNumber*>*liveOverlayPeers;
@property(nonatomic,strong)NSMutableSet<NSNumber*>*nativeAppKitPeers;
@property(nonatomic,strong)NSMutableSet<NSNumber*>*frameHandoffPeers;
@property(nonatomic,strong)NSMutableDictionary<NSNumber*,NSNumber*>*externalPrimaryWindows;
@property(nonatomic,strong)NSMutableDictionary<NSString*,NSNumber*>*lastExternalFrameIDs;
@property(nonatomic,strong)NSMutableDictionary<NSNumber*,dispatch_source_t> *exits;
@property(nonatomic,copy)NSString *expected;
@property(nonatomic)NSSize size;
@property(nonatomic)double scale;
@property(nonatomic)uint64_t deviceRegistryID;
@property(nonatomic)BOOL focused,stopped;
@property(nonatomic)pid_t previousPID;
@property(nonatomic)uint64_t previousWindow,inputSequence,lastInputWindow;
@property(nonatomic)pid_t lastInputPID,desktopPID;
@property(nonatomic)uint64_t desktopWindow,desktopGeneration;
@property(nonatomic)uint64_t nextCardOrder;
@property(nonatomic)BOOL renderedMetal,cardClickConsumed;
@end
static NSString*key(pid_t pid,uint64_t window){return [NSString stringWithFormat:@"%d:%llu",pid,(unsigned long long)window];}
static void context(CALayer*layer,uint32_t value){((void(*)(id,SEL,uint32_t))objc_msgSend)(layer,@selector(setContextId:),value);}
static NSArray*rectFacts(CGRect r){return @[@(r.origin.x),@(r.origin.y),@(r.size.width),@(r.size.height)];}
static NSDictionary*layerFacts(CALayer*l){return l?@{@"frame":rectFacts(l.frame),@"bounds":rectFacts(l.bounds),@"position":@[@(l.position.x),@(l.position.y)],@"anchor":@[@(l.anchorPoint.x),@(l.anchorPoint.y)],@"scale":@(l.contentsScale),@"flipped":@(l.geometryFlipped),@"masks":@(l.masksToBounds)}:@{};}
static void cardAnimation(CALayer*layer,NSString*property,id from,id to){
 if([from isEqual:to])return;CABasicAnimation*a=[CABasicAnimation animationWithKeyPath:property];a.fromValue=from;a.toValue=to;a.duration=.28;a.timingFunction=[CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];[layer addAnimation:a forKey:[@"ready.card." stringByAppendingString:property]];
}
static CGRect displayedFrame(RHGWineNode*n){return n.layer.presentationLayer?n.layer.presentationLayer.frame:n.frame;}
@implementation RHGWineScene
-(instancetype)initWithView:(NSView*)view expectedExecutable:(NSString*)path deviceRegistryID:(uint64_t)device {
 if((self=[super init])){RHGWineWindowsInit(&state);_view=view;_root=view.layer;_expected=[path copy];_deviceRegistryID=device;_nodes=[NSMutableDictionary new];_versions=[NSMutableDictionary new];_sourceGeometryPeers=[NSMutableSet new];_inputGatePeers=[NSMutableSet new];_liveOverlayPeers=[NSMutableSet new];_nativeAppKitPeers=[NSMutableSet new];_frameHandoffPeers=[NSMutableSet new];_externalPrimaryWindows=[NSMutableDictionary new];_lastExternalFrameIDs=[NSMutableDictionary new];_exits=[NSMutableDictionary new];_container=[CALayer layer];_container.geometryFlipped=YES;_container.masksToBounds=YES;_scale=1;}
 return self;
}
-(uint32_t)activeKind{return state.active>=0?state.windows[state.active].kind:0;}
-(pid_t)activePID{return state.active>=0?state.windows[state.active].pid:0;}
-(uint64_t)activeWindow{return state.active>=0?state.windows[state.active].hwnd:0;}
-(uint32_t)activeContext{return state.active>=0?state.windows[state.active].context:0;}
-(BOOL)bitmapActive{return state.active>=0&&state.windows[state.active].kind==RHG_WINE_BITMAP;}
-(BOOL)hasSurface{return state.active>=0;}
-(BOOL)inputGateSupported{return [self.inputGatePeers containsObject:@(self.activePID)];}
-(BOOL)liveOverlaySupported{
 if([self.nativeAppKitPeers containsObject:@(self.activePID)]&&(!self.hasSurface||self.activeKind!=RHG_WINDOW_OPENGL))return NO;
 return [self.liveOverlayPeers containsObject:@(self.activePID)];
}
-(BOOL)cardsActive{return self.cardPresentation&&!self.renderedMetal&&self.bitmapActive;}
-(NSArray<NSNumber*>*)cardIndices {
 NSMutableArray<NSNumber*>*indices=[NSMutableArray new];
 for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++){RHGWineWindow*w=&state.windows[i];if(w->pid&&w->ready&&(w->flags&RHG_WINE_VISIBLE)&&!(w->flags&RHG_WINE_TOOL)&&w->kind==RHG_WINE_BITMAP)[indices addObject:@(i)];}
 [indices sortUsingComparator:^NSComparisonResult(NSNumber*a,NSNumber*b){RHGWineWindow*x=&self->state.windows[a.unsignedIntValue],*y=&self->state.windows[b.unsignedIntValue];uint64_t ax=self.nodes[key(x->pid,x->hwnd)].cardOrder,by=self.nodes[key(y->pid,y->hwnd)].cardOrder;return ax<by?NSOrderedAscending:ax>by?NSOrderedDescending:NSOrderedSame;}];return indices;
}
-(BOOL)moveCard:(int)direction {
 if(!self.cardsActive||!direction)return NO;
 NSArray<NSNumber*>*cards=[self cardIndices];NSUInteger current=[cards indexOfObject:@(state.active)];
 if(current==NSNotFound||cards.count<2)return NO;
 NSInteger step=direction>0?1:-1;
 for(NSInteger next=(NSInteger)current+step;next>=0&&next<(NSInteger)cards.count;next+=step){
  RHGWineWindow*w=&state.windows[cards[next].unsignedIntValue];if(w->flags&RHG_WINE_DISABLED)continue;
  return [self focusWindow:w->hwnd pid:w->pid version:self.versions[@(w->pid)].unsignedIntValue generation:w->generation];
 }return NO;
}
-(NSDictionary*)facts{
 NSMutableArray*entries=[NSMutableArray new];unsigned visibleInteractive=0;
 for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++){
  RHGWineWindow*w=&state.windows[i];if(!w->pid)continue;
  if(w->ready&&(w->flags&RHG_WINE_VISIBLE)&&!(w->flags&RHG_WINE_TOOL))visibleInteractive++;
  RHGWineNode*n=self.nodes[key(w->pid,w->hwnd)];CGRect frame=n?n.frame:CGRectZero;
  [entries addObject:@{@"pid":@(w->pid),@"window":@(w->hwnd),@"generation":@(w->generation),@"owner":@(w->owner),@"flags":@(w->flags),@"order":@(w->order),@"cursorImage":@(n.cursor!=nil),@"ready":@(w->ready),@"context":@(w->context),@"desktopRect":@[@(w->x),@(w->y),@(w->width),@(w->height)],@"hostedRect":@[@(frame.origin.x),@(frame.origin.y),@(frame.size.width),@(frame.size.height)],@"presentationRect":rectFacts(n?displayedFrame(n):CGRectZero),@"layer":layerFacts(n.layer)}];
 }
 return @{@"cardsActive":@(self.cardsActive),@"cardCount":self.cardsActive?@([self cardIndices].count):@0,@"peers":@(state.peerCount),@"windows":@(state.windowCount),@"activeWindow":@(self.activeWindow),@"activeKind":@(self.hasSurface?self.activeKind:0),@"directMetalContext":@(self.view.layer==self.root&&self.hasSurface&&state.windows[state.active].kind==RHG_WINE_METAL),@"directRendererContext":@(self.view.layer==self.root&&self.hasSurface&&!self.bitmapActive),@"visibleInteractiveWindows":@(visibleInteractive),@"entries":entries,@"viewFrame":rectFacts(self.view.frame),@"viewBounds":rectFacts(self.view.bounds),@"backingLayer":layerFacts(self.view.layer),@"hostVisible":@(self.view.window.visible),@"hostOnActiveSpace":@(self.view.window.onActiveSpace),@"hostKey":@(self.view.window.keyWindow),@"applicationActive":@(NSApp.active)};
}
-(NSCursor*)activeCursor{return self.nodes[key(self.activePID,self.activeWindow)].cursor;}
-(RHGVirtualPointer)pointerForPID:(pid_t)pid window:(uint64_t)window {
 RHGWineNode*n=self.nodes[key(pid,window)];return n?n->pointer:(RHGVirtualPointer){.associated=true,.x=.5,.y=.5};
}
-(void)storePointer:(RHGVirtualPointer)value pid:(pid_t)pid window:(uint64_t)window {
 RHGWineNode*n=self.nodes[key(pid,window)];if(n)n->pointer=value;
}
-(uint32_t)copyWindows:(RHGHostWineWindow*)windows capacity:(uint32_t)capacity {
 uint32_t count=0;if(self.stopped||!windows)return 0;
 NSMutableArray<NSNumber*>*indices=[NSMutableArray new];for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++)if(state.windows[i].pid)[indices addObject:@(i)];
 if(self.cardPresentation)[indices sortUsingComparator:^NSComparisonResult(NSNumber*a,NSNumber*b){RHGWineWindow*x=&self->state.windows[a.unsignedIntValue],*y=&self->state.windows[b.unsignedIntValue];return self.nodes[key(x->pid,x->hwnd)].cardOrder<self.nodes[key(y->pid,y->hwnd)].cardOrder?NSOrderedAscending:NSOrderedDescending;}];
 for(NSNumber*entry in indices){if(count>=capacity)break;unsigned i=entry.unsignedIntValue;
  RHGWineWindow*w=&state.windows[i];if(!w->pid||!w->ready||!(w->flags&RHG_WINE_VISIBLE)||(w->flags&RHG_WINE_TOOL))continue;
  RHGHostWineWindow item={.pid=w->pid,.processVersion=self.versions[@(w->pid)].unsignedIntValue,.flags=w->flags,.kind=w->kind,.windowID=w->hwnd,.generation=w->generation,.ownerID=w->owner,.active=state.active==(int)i};
  NSString*title=self.nodes[key(w->pid,w->hwnd)].title;
  if(title.length)[title getCString:item.title maxLength:sizeof item.title encoding:NSUTF8StringEncoding];
  windows[count++]=item;
 }
 return count;
}
-(BOOL)focusWindow:(uint64_t)window pid:(pid_t)pid version:(uint32_t)version generation:(uint64_t)generation {
 if(self.stopped||!version||self.versions[@(pid)].unsignedIntValue!=version||!RHGWineWindowFocus(&state,pid,window,generation))return NO;
 [self layout];return YES;
}
-(void)stop {
 if(self.stopped)return;self.stopped=YES;
 for(dispatch_source_t exit in self.exits.allValues)dispatch_source_cancel(exit);
 [self.exits removeAllObjects];for(RHGWineNode*n in self.nodes.allValues){context(n.layer,0);context(n.pendingLayer,0);}
 [self.nodes removeAllObjects];[self.sourceGeometryPeers removeAllObjects];[self.inputGatePeers removeAllObjects];[self.liveOverlayPeers removeAllObjects];[self.nativeAppKitPeers removeAllObjects];[self.frameHandoffPeers removeAllObjects];[self.externalPrimaryWindows removeAllObjects];[self.lastExternalFrameIDs removeAllObjects];if(self.view.layer==self.container)self.view.layer=self.root;context(self.root,0);RHGWineWindowsInit(&state);self.changed=nil;
}
-(BOOL)admit:(pid_t)pid version:(uint32_t)version {
 if(self.versions[@(pid)])return self.versions[@(pid)].unsignedIntValue==version;
 char path[PROC_PIDPATHINFO_MAXSIZE]={0};struct proc_bsdinfo info={0};
 if(pid<=0||!version||proc_pidpath(pid,path,sizeof path)<=0||!RHGMatchesExecutable(path,self.expected.fileSystemRepresentation,self.wineLoaderIdentity)||
    proc_pidinfo(pid,PROC_PIDTBSDINFO,0,&info,sizeof info)!=sizeof info||
    !RHGWinePeerAdmit(&state,pid,info.pbi_start_tvsec,info.pbi_start_tvusec))return NO;
 dispatch_source_t exit=dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC,(uintptr_t)pid,DISPATCH_PROC_EXIT,dispatch_get_main_queue());
 if(!exit){RHGWinePeerRemove(&state,pid);return NO;}
 self.versions[@(pid)]=@(version);self.exits[@(pid)]=exit;__weak RHGWineScene*weak=self;
 dispatch_source_set_event_handler(exit,^{RHGWineScene*s=weak;if(!s||s.stopped||s.versions[@(pid)].unsignedIntValue!=version)return;
  NSMutableArray*remove=[NSMutableArray new];for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++)if(s->state.windows[i].pid==pid)[remove addObject:key(pid,s->state.windows[i].hwnd)];
  for(NSString*k in remove){RHGWineNode*n=s.nodes[k];context(n.layer,0);context(n.pendingLayer,0);[n.layer removeFromSuperlayer];[n.pendingLayer removeFromSuperlayer];[n.caption removeFromSuperlayer];[n.shadow removeFromSuperlayer];[s.nodes removeObjectForKey:k];}
  RHGWinePeerRemove(&s->state,pid);dispatch_source_cancel(s.exits[@(pid)]);[s.exits removeObjectForKey:@(pid)];[s.versions removeObjectForKey:@(pid)];[s.sourceGeometryPeers removeObject:@(pid)];[s.inputGatePeers removeObject:@(pid)];[s.liveOverlayPeers removeObject:@(pid)];[s.nativeAppKitPeers removeObject:@(pid)];[s.frameHandoffPeers removeObject:@(pid)];[s.externalPrimaryWindows removeObjectForKey:@(pid)];for(NSString*k in [s.lastExternalFrameIDs.allKeys copy])if([k hasPrefix:[NSString stringWithFormat:@"%d:",pid]])[s.lastExternalFrameIDs removeObjectForKey:k];[s layout];
 });dispatch_resume(exit);return YES;
}
-(int)desktopIndex {
 int index=RHGWineWindowFind(&state,self.desktopPID,self.desktopWindow);
 return index>=0&&state.windows[index].generation==self.desktopGeneration&&state.windows[index].ready?index:-1;
}
-(void)updateDesktopAnchor {
 int index=[self desktopIndex];
 if(state.active>=0&&RHGWindowRendererKind(state.windows[state.active].kind))index=state.active;
 if(index<0){
  for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++){RHGWineWindow*w=&state.windows[i];if(w->pid&&w->ready&&(w->flags&RHG_WINE_VISIBLE)&&!(w->flags&RHG_WINE_TOOL)&&!w->owner){index=(int)i;break;}}
  if(index<0)index=state.active;
 }
 if(index>=0){RHGWineWindow*w=&state.windows[index];self.desktopPID=w->pid;self.desktopWindow=w->hwnd;self.desktopGeneration=w->generation;}
 else{self.desktopPID=0;self.desktopWindow=0;self.desktopGeneration=0;}
}
-(CGRect)frameFor:(unsigned)index depth:(unsigned)depth {
 RHGWineWindow*w=&state.windows[index];
 if(RHGWindowRendererKind(w->kind)){
  if(w->kind==RHG_WINDOW_OPENGL&&[self.nativeAppKitPeers containsObject:@(w->pid)]&&w->width>0&&w->height>0){
   double scale=fmin(self.size.width/w->width,self.size.height/w->height);
   return CGRectMake((self.size.width-w->width*scale)/2,(self.size.height-w->height*scale)/2,w->width*scale,w->height*scale);
  }
  return (CGRect){CGPointZero,self.size};
 }
 if(self.cardsActive){
  if(w->flags&RHG_WINE_TOOL){
   int parentIndex=RHGWineWindowFind(&state,w->pid,w->owner);if(parentIndex<0||parentIndex==(int)index)parentIndex=state.active;
   if(parentIndex>=0&&parentIndex!=(int)index&&depth<8){
    RHGWineWindow*p=&state.windows[parentIndex];CGRect parent=[self frameFor:(unsigned)parentIndex depth:depth+1];double scale=parent.size.width/p->width;
    CGRect frame=CGRectMake(parent.origin.x+(w->x-p->x)*scale,parent.origin.y+(w->y-p->y)*scale,w->width*scale,w->height*scale);
    frame.origin.x=fmax(0,fmin(frame.origin.x,self.size.width-frame.size.width));frame.origin.y=fmax(40,fmin(frame.origin.y,self.size.height-220-frame.size.height));return frame;
   }
  }else{
   NSArray<NSNumber*>*cards=[self cardIndices];NSUInteger own=[cards indexOfObject:@(index)],selected=[cards indexOfObject:@(state.active)];
   double availableHeight=fmax(1,self.size.height-300);
   // Wine bitmap geometry is in backing-scaled Cocoa points. Restore a readable
   // UI size on Retina, without changing guest DPI, window coordinates or Metal.
   double uiScale=[self.nativeAppKitPeers containsObject:@(w->pid)]?1:fmin(3,fmax(1,self.scale));
   double scale=fmin(uiScale,fmin(fmax(1,self.size.width*.70)/w->width,availableHeight/w->height));
   if((int)index!=state.active)scale*=.88;
   double maxWidth=0;for(NSNumber*entry in cards){RHGWineWindow*c=&state.windows[entry.unsignedIntValue];double fitted=fmin(uiScale,fmin(fmax(1,self.size.width*.70)/c->width,availableHeight/c->height));maxWidth=fmax(maxWidth,c->width*fitted);}
   double stride=fmin(self.size.width*.78,maxWidth+96);
   double delta=own!=NSNotFound&&selected!=NSNotFound?(double)own-(double)selected:0;
   return CGRectMake((self.size.width-w->width*scale)/2+delta*stride,80+(availableHeight-w->height*scale)/2,w->width*scale,w->height*scale);
  }
 }
 double scale=fmin(1,fmin(fmax(1,self.size.width-32)/w->width,fmax(1,self.size.height-48)/w->height));
 CGRect frame=CGRectMake((self.size.width-w->width*scale)/2,(self.size.height-w->height*scale)/2,w->width*scale,w->height*scale);
 int anchor=[self desktopIndex],parentIndex=-1;
 if((int)index!=anchor&&depth<8){
  if(w->owner)for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++)if(state.windows[i].pid&&state.windows[i].hwnd==w->owner){parentIndex=(int)i;break;}
  /* Combo lists and other transient desktop children need not have GW_OWNER.
   * They still use the same Win32 desktop coordinates as the main window. */
  if(parentIndex<0)parentIndex=anchor;
  if(parentIndex>=0&&parentIndex!=(int)index){
   CGRect owner=[self frameFor:(unsigned)parentIndex depth:depth+1];RHGWineWindow*parent=&state.windows[parentIndex];double sx=owner.size.width/parent->width,sy=owner.size.height/parent->height;
   frame=CGRectMake(owner.origin.x+(w->x-parent->x)*sx,owner.origin.y+(w->y-parent->y)*sy,w->width*sx,w->height*sy);
  }
 }
 frame.origin.x=fmax(0,fmin(frame.origin.x,self.size.width-frame.size.width));frame.origin.y=fmax(0,fmin(frame.origin.y,self.size.height-frame.size.height));return frame;
}
-(BOOL)enqueue:(RHGInput)input pid:(pid_t)pid window:(uint64_t)window {
 RHGWineNode*n=self.nodes[key(pid,window)];if(!n||self.inputSequence>=UINT64_MAX-1)return NO;
 if(self.lastInputPID!=pid||self.lastInputWindow!=window)RHGWineInputBarrier(&n->queue);
 self.lastInputPID=pid;self.lastInputWindow=window;
 return RHGWineInputPush(&n->queue,input,++self.inputSequence);
}
-(void)queueFocus:(BOOL)focus pid:(pid_t)pid window:(uint64_t)window {
 RHGWineNode*n=self.nodes[key(pid,window)];if(!n)return;RHGInput change={.type=RHG_FOCUS,.keyCode=focus,.timestamp=CACurrentMediaTime()};
 if(!focus)RHGWineInputClear(&n->queue);if(![self enqueue:change pid:pid window:window])[self stop];
}
-(void)layout {
 if(self.stopped)return;RHGWineWindowSelect(&state);[self updateDesktopAnchor];
 if(self.externalFrameOnly){
  /* External output must never show the game's CAContext on the local Mac
   * display. Frame IOSurfaces are independently copied by the registered
   * external sink; no hidden/minimized-window behavior is relied upon. */
  [CATransaction begin];[CATransaction setDisableActions:YES];
  context(self.root,0);if(self.view.layer!=self.container)self.view.layer=self.container;
  for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++){
   RHGWineWindow*w=&state.windows[i];if(!w->pid)continue;RHGWineNode*n=self.nodes[key(w->pid,w->hwnd)];if(!n)continue;
   context(n.layer,0);context(n.pendingLayer,0);[n.layer removeFromSuperlayer];[n.pendingLayer removeFromSuperlayer];
   [n.caption removeFromSuperlayer];[n.shadow removeFromSuperlayer];
  }
  [CATransaction commit];if(self.changed)self.changed();return;
 }
 if(self.hasSurface&&!self.bitmapActive)self.renderedMetal=YES;
 if(self.previousPID!=self.activePID||self.previousWindow!=self.activeWindow){
  [self queueFocus:NO pid:self.previousPID window:self.previousWindow];self.previousPID=self.activePID;self.previousWindow=self.activeWindow;
  [self queueFocus:self.focused pid:self.activePID window:self.activeWindow];
 }
 [CATransaction begin];[CATransaction setDisableActions:YES];
 unsigned preparing=0;
 for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++){RHGWineWindow*w=&state.windows[i];if(w->pid&&(w->flags&RHG_WINE_VISIBLE)&&((RHGWindowRendererKind(w->pendingKind)&&w->pendingContext)||(!w->ready&&RHGWindowRendererKind(w->kind)&&w->context)))preparing++;}
 /* Source-geometry peers use one explicit host child even at equal logical
  * sizes: the NSView backing host may inherit a different drawable/DPI extent. */
 BOOL direct=RHGWineWindowDirect(&state)&&!preparing&&(![self.sourceGeometryPeers containsObject:@(self.activePID)]||[self.nativeAppKitPeers containsObject:@(self.activePID)]);
 if(direct){RHGWineWindow*w=&state.windows[state.active];RHGWineNode*n=self.nodes[key(w->pid,w->hwnd)];
  direct=fabs(w->width-self.size.width)<.01&&fabs(w->height-self.size.height)<.01&&n.contentX==0&&n.contentY==0&&fabs(n.sourceWidth-w->width)<.01&&fabs(n.sourceHeight-w->height)<.01;
 }
 if(direct){if(self.view.layer!=self.root)self.view.layer=self.root;context(self.root,state.windows[state.active].context);}
 else {
  context(self.root,0);if(self.view.layer!=self.container)self.view.layer=self.container;self.container.contentsScale=self.scale;
 }
 for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++){
  RHGWineWindow*w=&state.windows[i];if(!w->pid)continue;RHGWineNode*n=self.nodes[key(w->pid,w->hwnd)];if(!n)continue;
  BOOL show=!direct&&w->ready&&(w->flags&RHG_WINE_VISIBLE);
  if(state.active>=0&&RHGWindowRendererKind(state.windows[state.active].kind)&&w->order<state.windows[state.active].order)show=NO;
  uint32_t pending=(w->flags&RHG_WINE_VISIBLE)?(RHGWindowRendererKind(w->pendingKind)?w->pendingContext:!w->ready&&RHGWindowRendererKind(w->kind)?w->context:0):0;
  // An AppKit context can acquire a Metal child while its existing host is visible.
  // Keep the same host until the producer confirms the first Metal presentation.
  if(show&&pending==w->context)pending=0;
  if(pending){
   if(!n.pendingLayer)n.pendingLayer=[NSClassFromString(@"CALayerHost") new];
   double sx=self.size.width/w->width,sy=self.size.height/w->height;
   if((w->kind==RHG_WINDOW_OPENGL||w->pendingKind==RHG_WINDOW_OPENGL)&&[self.nativeAppKitPeers containsObject:@(w->pid)])sx=sy=fmin(sx,sy);
   n.pendingLayer.bounds=CGRectMake(n.contentX,n.contentY,w->width,w->height);n.pendingLayer.position=CGPointMake(self.size.width/2,self.size.height/2);n.pendingLayer.affineTransform=CGAffineTransformMakeScale(sx,sy);n.pendingLayer.zPosition=-100000;context(n.pendingLayer,pending);
   if(n.pendingLayer.superlayer!=self.container)[self.container addSublayer:n.pendingLayer];
  }else if(n.pendingLayer){context(n.pendingLayer,0);[n.pendingLayer removeFromSuperlayer];n.pendingLayer=nil;}
  CGRect priorFrame=n.frame;n.frame=[self frameFor:i depth:0];
  BOOL card=show&&self.cardsActive&&!(w->flags&RHG_WINE_TOOL);
  if(!card&&n.cardShown){[n.caption removeFromSuperlayer];n.caption=nil;[n.shadow removeFromSuperlayer];n.shadow=nil;n.cardShown=NO;n.layer.cornerRadius=0;[n.layer removeAnimationForKey:@"ready.card.position"];[n.layer removeAnimationForKey:@"ready.card.transform"];[n.layer removeAnimationForKey:@"ready.card.opacity"];}
  if(!show){context(n.layer,0);[n.layer removeFromSuperlayer];continue;}
  CALayer*presented=card?(n.layer.presentationLayer ?: n.layer):nil;CGPoint fromPosition=card?presented.position:CGPointZero;CATransform3D fromTransform=card?presented.transform:CATransform3DIdentity;float fromOpacity=card?presented.opacity:1;
  BOOL animateCard=card&&(!n.cardShown||!CGRectEqualToRect(priorFrame,n.frame));
  n.layer.opaque=RHGWindowRendererKind(w->kind);n.layer.bounds=CGRectMake(n.contentX,n.contentY,w->width,w->height);
  n.layer.affineTransform=CGAffineTransformMakeScale(n.frame.size.width/w->width,n.frame.size.height/w->height);
  n.layer.position=CGPointMake(CGRectGetMidX(n.frame),CGRectGetMidY(n.frame));
  n.layer.zPosition=(CGFloat)w->order;n.layer.masksToBounds=YES;if(card)n.layer.cornerRadius=6;n.layer.opacity=card&&state.active!=(int)i?.66:preparing?.98:1;context(n.layer,w->context);
  if(n.layer.superlayer!=self.container)[self.container addSublayer:n.layer];
  if(card){
   if(!n.caption){n.caption=[CATextLayer layer];n.caption.alignmentMode=kCAAlignmentCenter;n.caption.truncationMode=kCATruncationEnd;n.caption.shadowColor=NSColor.blackColor.CGColor;n.caption.shadowOpacity=.4;n.caption.shadowRadius=5;n.caption.shadowOffset=CGSizeMake(0,1);[self.container addSublayer:n.caption];}
   if(!n.shadow){n.shadow=[CALayer layer];n.shadow.backgroundColor=[NSColor colorWithWhite:0 alpha:.18].CGColor;n.shadow.cornerRadius=6;n.shadow.shadowColor=NSColor.blackColor.CGColor;n.shadow.shadowOpacity=.22;n.shadow.shadowRadius=14;n.shadow.shadowOffset=CGSizeMake(0,5);[self.container addSublayer:n.shadow];}
   CGPoint oldCaption=(n.caption.presentationLayer ?: n.caption).position,oldShadow=(n.shadow.presentationLayer ?: n.shadow).position;
   n.caption.contentsScale=self.scale;NSString*captionText=n.title.length?n.title:@"Finestra";if(![[(NSAttributedString*)n.caption.string string]isEqualToString:captionText])n.caption.string=[[NSAttributedString alloc]initWithString:captionText attributes:@{NSFontAttributeName:[NSFont systemFontOfSize:18 weight:NSFontWeightSemibold],NSForegroundColorAttributeName:NSColor.whiteColor}];
   n.caption.frame=CGRectMake(n.frame.origin.x,n.frame.origin.y-38,n.frame.size.width,28);n.caption.zPosition=n.layer.zPosition+.1;n.caption.opacity=n.layer.opacity;
   n.shadow.frame=n.frame;n.shadow.zPosition=n.layer.zPosition-.1;n.shadow.opacity=n.layer.opacity;
   if(animateCard||!n.shadow.shadowPath){CGPathRef shadowPath=CGPathCreateWithRoundedRect(n.shadow.bounds,6,6,NULL);n.shadow.shadowPath=shadowPath;CGPathRelease(shadowPath);}
   if(animateCard){
    if(!n.cardShown){fromPosition=CGPointMake(n.layer.position.x+64,n.layer.position.y);fromTransform=n.layer.transform;fromOpacity=0;oldCaption=CGPointMake(n.caption.position.x+64,n.caption.position.y);oldShadow=fromPosition;}
    cardAnimation(n.layer,@"position",[NSValue valueWithPoint:fromPosition],[NSValue valueWithPoint:n.layer.position]);cardAnimation(n.layer,@"transform",[NSValue valueWithCATransform3D:fromTransform],[NSValue valueWithCATransform3D:n.layer.transform]);cardAnimation(n.layer,@"opacity",@(fromOpacity),@(n.layer.opacity));
    cardAnimation(n.caption,@"position",[NSValue valueWithPoint:oldCaption],[NSValue valueWithPoint:n.caption.position]);cardAnimation(n.shadow,@"position",[NSValue valueWithPoint:oldShadow],[NSValue valueWithPoint:n.shadow.position]);
   }n.cardShown=YES;
  }
 }
 [CATransaction commit];if(self.changed)self.changed();
}
-(void)resize:(NSSize)size scale:(double)scale{if(isfinite(size.width)&&isfinite(size.height)&&size.width>=1&&size.height>=1&&isfinite(scale)&&scale>0){self.size=size;self.scale=scale;[self layout];}}
-(void)setFocused:(BOOL)focused{if(_focused==focused)return;_focused=focused;[self queueFocus:focused pid:self.activePID window:self.activeWindow];}
-(BOOL)input:(RHGInput)input {
 if(input.type==RHG_FOCUS&&input.keyCode<2)_focused=input.keyCode!=0;
 if(self.stopped||state.active<0)return YES;
 BOOL pointer=input.type>=RHG_MOUSE_MOVE&&input.type<=RHG_SCROLL;
 int target=state.active;
 if(pointer&&self.activeKind==RHG_WINDOW_OPENGL&&[self.nativeAppKitPeers containsObject:@(self.activePID)]){
  CGRect frame=[self frameFor:(unsigned)target depth:0];CGPoint point=CGPointMake(input.x*self.size.width,input.y*self.size.height);
  if(!CGRectContainsPoint(frame,point)&&input.type!=RHG_MOUSE_UP)return YES;
  if(frame.size.width<=0||frame.size.height<=0)return YES;
  input.x=fmax(0,fmin(1,(point.x-frame.origin.x)/frame.size.width));input.y=fmax(0,fmin(1,(point.y-frame.origin.y)/frame.size.height));
 }
 if(pointer&&self.bitmapActive){
  if(self.cardClickConsumed&&input.type==RHG_MOUSE_UP){self.cardClickConsumed=NO;return YES;}
  CGPoint point=CGPointMake(input.x*self.size.width,input.y*self.size.height);int hit=-1;uint64_t order=0;
  for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++){RHGWineWindow*w=&state.windows[i];if(!w->pid||!w->ready||!(w->flags&RHG_WINE_VISIBLE))continue;RHGWineNode*n=self.nodes[key(w->pid,w->hwnd)];CGRect area=self.cardsActive?displayedFrame(n):n.frame;if(n&&CGRectContainsPoint(area,point)&&w->order>order){hit=(int)i;order=w->order;}}
  if(hit>=0&&(state.windows[hit].flags&RHG_WINE_TOOL))target=hit; /* A menu receives pointer input without stealing keyboard focus. */
  else if(input.type==RHG_MOUSE_DOWN&&hit>=0){BOOL selectOnly=self.cardsActive&&hit!=state.active;RHGWineWindow*w=&state.windows[hit];RHGWineWindowFocus(&state,w->pid,w->hwnd,w->generation);[self layout];target=state.active;if(selectOnly){self.cardClickConsumed=YES;return YES;}}
  RHGWineWindow*w=&state.windows[target];RHGWineNode*n=self.nodes[key(w->pid,w->hwnd)];CGRect frame=self.cardsActive?displayedFrame(n):n.frame;
  if(!CGRectContainsPoint(frame,point)&&input.type!=RHG_MOUSE_UP)return YES;
  input.x=fmax(0,fmin(1,(point.x-frame.origin.x)/frame.size.width));input.y=fmax(0,fmin(1,(point.y-frame.origin.y)/frame.size.height));
 }
 RHGWineWindow*w=&state.windows[target];return [self enqueue:input pid:w->pid window:w->hwnd];
}
-(BOOL)validateExternalFrameRequest:(const RHGWineFrameRequest*)q pid:(pid_t)pid auditVersion:(uint32_t)version {
 if(!self.externalFrameOnly||self.stopped||!q||q->sessionVersion!=RHG_WINE_SESSION_VERSION||
    ![self.frameHandoffPeers containsObject:@(pid)]||self.versions[@(pid)].unsignedIntValue!=version||
    !self.versions[@(pid)]||!RHGWinePeerSequence(&state,pid,q->requestID))return NO;
 const int index=RHGWineWindowFind(&state,pid,q->windowID);
 if(index<0)return NO;
 const RHGWineWindow*w=&state.windows[index];
 if(w->generation!=q->generation||w->context!=q->contextID||w->kind!=RHG_WINE_METAL||
    self.externalPrimaryWindows[@(pid)].unsignedLongLongValue!=q->windowID||
    q->deviceRegistryID!=self.deviceRegistryID||!q->frameID||!q->width||!q->height||
    q->width>8192||q->height>8192||(uint64_t)q->width*q->height>33554432||
    q->bytesPerRow<(uint64_t)q->width*4||q->bytesPerRow>q->width*4+65536||
    (q->pixelFormat!=RHG_FRAME_FORMAT_BGRA8&&q->pixelFormat!=RHG_FRAME_FORMAT_RGBA8)||
    (q->flags&~RHG_FRAME_FLAG_SRGB)||q->reserved)return NO;
 NSString*identity=key(pid,q->windowID);
 uint64_t prior=self.lastExternalFrameIDs[identity].unsignedLongLongValue;return prior?q->frameID>=prior:q->frameID>0;
}
-(BOOL)externalFrameRequestWasAccepted:(const RHGWineFrameRequest*)q pid:(pid_t)pid {
 if(!q||!self.externalFrameOnly||![self.frameHandoffPeers containsObject:@(pid)]||
    self.externalPrimaryWindows[@(pid)].unsignedLongLongValue!=q->windowID)return NO;
 const int index=RHGWineWindowFind(&state,pid,q->windowID);if(index<0)return NO;
 const RHGWineWindow*w=&state.windows[index];if(w->generation!=q->generation||w->context!=q->contextID)return NO;
 return self.lastExternalFrameIDs[key(pid,q->windowID)].unsignedLongLongValue==q->frameID&&q->frameID!=0;
}
-(BOOL)commitExternalFrameRequest:(const RHGWineFrameRequest*)q pid:(pid_t)pid {
 if(!q||!self.externalFrameOnly||![self.frameHandoffPeers containsObject:@(pid)]||
    self.externalPrimaryWindows[@(pid)].unsignedLongLongValue!=q->windowID)return NO;
 const int index=RHGWineWindowFind(&state,pid,q->windowID);if(index<0)return NO;
 const RHGWineWindow*w=&state.windows[index];if(w->generation!=q->generation||w->context!=q->contextID)return NO;
 NSString*identity=key(pid,q->windowID);uint64_t prior=self.lastExternalFrameIDs[identity].unsignedLongLongValue;
 if(q->frameID==prior&&prior)return YES;if(q->frameID<prior||!q->frameID)return NO;
 const BOOL alreadyReady=w->ready;
 if(!RHGWineWindowReady(&state,pid,q->windowID,q->generation,q->contextID))return NO;
 self.lastExternalFrameIDs[identity]=@(q->frameID);if(!alreadyReady)[self layout];return YES;
}
-(uint32_t)handle:(const RHGWineRequest*)q pid:(pid_t)pid auditVersion:(uint32_t)version reply:(RHGReply*)reply {
 if(self.stopped)return RHG_STOPPED;
 if(q->sessionVersion!=RHG_WINE_SESSION_VERSION)return RHG_UNSUPPORTED;
 if(q->op==RHG_WINE_HELLO){if((q->flags&RHG_WINE_CLIENT_LIVE_OVERLAY)&&!(q->flags&RHG_WINE_CLIENT_INPUT_GATE))return RHG_REJECTED;if(q->flags&~(RHG_WINE_CLIENT_SOURCE_GEOMETRY|RHG_WINE_CLIENT_INPUT_GATE|RHG_WINE_CLIENT_LIVE_OVERLAY|RHG_WINE_CLIENT_FRAME_HANDOFF|RHG_WINDOW_CLIENT_NATIVE_APPKIT)||![self admit:pid version:version])return RHG_REJECTED;if(self.externalFrameOnly&&(!(q->flags&RHG_WINE_CLIENT_FRAME_HANDOFF)||!q->windowID))return RHG_REJECTED;if(q->flags&RHG_WINE_CLIENT_FRAME_HANDOFF){if(!self.externalFrameOnly||!q->windowID)return RHG_REJECTED;[self.frameHandoffPeers addObject:@(pid)];self.externalPrimaryWindows[@(pid)]=@(q->windowID);}if(q->flags&RHG_WINDOW_CLIENT_NATIVE_APPKIT)[self.nativeAppKitPeers addObject:@(pid)];if(q->flags&RHG_WINE_CLIENT_SOURCE_GEOMETRY)[self.sourceGeometryPeers addObject:@(pid)];if(q->flags&RHG_WINE_CLIENT_INPUT_GATE)[self.inputGatePeers addObject:@(pid)];if(q->flags&RHG_WINE_CLIENT_LIVE_OVERLAY)[self.liveOverlayPeers addObject:@(pid)];}
 else if(self.versions[@(pid)].unsignedIntValue!=version||!self.versions[@(pid)])return RHG_REJECTED;
 if(!RHGWinePeerSequence(&state,pid,q->requestID))return RHG_REJECTED;
 BOOL ok=YES;int index=RHGWineWindowFind(&state,pid,q->windowID);
 if(q->op>=RHG_WINE_BLUR_PREPARED&&q->op<=RHG_WINE_BLUR_UNAVAILABLE){
  return self.liveOverlaySupported&&pid==self.activePID&&index>=0&&q->windowID==self.activeWindow&&state.windows[index].generation==q->generation&&state.windows[index].context==q->contextID?RHG_OK:RHG_REJECTED;
 }
 if(q->op==RHG_WINE_CURSOR_IMAGE){
  if(index<0||state.windows[index].generation!=q->generation)return RHG_REJECTED;
  const RHGCursorImageRequest*image=(const void*)q;NSCursor*cursor=RHGDecodeCursor(image,q->h.msgh_size);if(!cursor)return RHG_REJECTED;
  self.nodes[key(pid,q->windowID)].cursor=cursor;return RHG_OK;
 }
 if(q->op==RHG_WINE_POINTER){
  if(index<0||state.windows[index].generation!=q->generation)return RHG_REJECTED;
  RHGWineNode*n=self.nodes[key(pid,q->windowID)];if(!n)return RHG_REJECTED;
  RHGVirtualPointer value=n->pointer;int32_t error=RHGVirtualPointerRequest(&value,q->kind,q->flags,q->x,q->y,true);
  reply->pointerError=error;if(error)return RHG_REJECTED;
  if(q->kind==RHG_POINTER_WARP||value.associated!=n->pointer.associated)RHGWineInputBarrier(&n->queue);
  n->pointer=value;reply->pointerCaptured=0;reply->pointerAssociated=value.associated;reply->pointerHideCount=value.hideCount;reply->pointerHiddenUntilMove=value.hiddenUntilMove;reply->pointerX=value.x;reply->pointerY=value.y;
  return RHG_OK; /* Pure virtual bookkeeping, including before first surface. */
 }
 if(q->op==RHG_WINE_WINDOW_TITLE){
  const RHGWineTitleRequest*t=(const void*)q;
  if(index<0||state.windows[index].generation!=t->generation||!memchr(t->title,0,sizeof t->title))return RHG_REJECTED;
  NSString*title=[[NSString alloc]initWithUTF8String:t->title];if(!title)return RHG_REJECTED;
  self.nodes[key(pid,t->windowID)].title=[[title componentsSeparatedByCharactersInSet:NSCharacterSet.controlCharacterSet]componentsJoinedByString:@" "];
 }else if(q->op==RHG_WINE_WINDOW_UPDATE){
  if(q->kind==RHG_WINDOW_OPENGL&&(![self.nativeAppKitPeers containsObject:@(pid)]||!q->contextID||!q->width||!q->height||q->deviceRegistryID||q->pixelFormat))return RHG_REJECTED;
  if(q->kind==RHG_WINE_METAL&&(q->deviceRegistryID!=self.deviceRegistryID||!q->contextID||!q->width||!q->height||
      !(q->pixelFormat==70||q->pixelFormat==71||q->pixelFormat==80||q->pixelFormat==81||q->pixelFormat==90||q->pixelFormat==115)))return RHG_REJECTED;
  if(q->reserved||q->width>8192||q->height>8192||(uint64_t)q->width*q->height>33554432||
     !isfinite(q->sourceWidth)||!isfinite(q->sourceHeight)||!isfinite(q->contentX)||!isfinite(q->contentY)||q->sourceWidth<1||q->sourceHeight<1||q->sourceWidth>16384||q->sourceHeight>16384||q->contentX<0||q->contentY<0||q->contentX+q->logicalWidth>q->sourceWidth+1||q->contentY+q->logicalHeight>q->sourceHeight+1)return RHG_REJECTED;
  RHGWineWindow w={.pid=pid,.hwnd=q->windowID,.generation=q->generation,.owner=q->ownerID,.context=q->contextID,.kind=q->kind,.flags=q->flags,.x=q->x,.y=q->y,.width=q->logicalWidth,.height=q->logicalHeight};
  ok=RHGWineWindowUpdate(&state,w);
  if(ok){NSString*k=key(pid,q->windowID);RHGWineNode*n=self.nodes[k];if(!n){n=[RHGWineNode new];n.cardOrder=++self.nextCardOrder;n->pointer=(RHGVirtualPointer){.associated=true,.x=.5,.y=.5};n.layer=[NSClassFromString(@"CALayerHost") new];self.nodes[k]=n;}n.sourceWidth=q->sourceWidth;n.sourceHeight=q->sourceHeight;n.contentX=q->contentX;n.contentY=q->contentY;}
 }else if(q->op==RHG_WINE_WINDOW_PRESENTED)ok=RHGWineWindowReady(&state,pid,q->windowID,q->generation,q->contextID);
 else if(q->op==RHG_WINE_WINDOW_CLOSED){ok=RHGWineWindowRemove(&state,pid,q->windowID,q->generation);if(ok){NSString*k=key(pid,q->windowID);context(self.nodes[k].layer,0);context(self.nodes[k].pendingLayer,0);[self.nodes[k].layer removeFromSuperlayer];[self.nodes[k].pendingLayer removeFromSuperlayer];[self.nodes[k].caption removeFromSuperlayer];[self.nodes[k].shadow removeFromSuperlayer];[self.nodes removeObjectForKey:k];}}
 else if(q->op==RHG_WINE_FOCUS)ok=RHGWineWindowFocus(&state,pid,q->windowID,q->generation);
 else if(q->op!=RHG_WINE_HELLO&&q->op!=RHG_WINE_POLL)return RHG_UNSUPPORTED;
 if(!ok)return RHG_REJECTED;
 if(q->op!=RHG_WINE_POLL)[self layout];
 if(q->op==RHG_WINE_HELLO)reply->framesInFlight=RHG_WINE_HELLO_CURSOR_IMAGES|RHG_WINE_HELLO_WINDOW_TITLES|RHG_WINE_HELLO_WINDOW_POINTERS|RHG_WINE_HELLO_SOURCE_GEOMETRY|RHG_WINE_HELLO_INPUT_GATE|RHG_WINE_HELLO_LIVE_OVERLAY|((q->flags&RHG_WINE_CLIENT_FRAME_HANDOFF)?RHG_WINE_HELLO_FRAME_HANDOFF:0)|((q->flags&RHG_WINDOW_CLIENT_NATIVE_APPKIT)?RHG_WINDOW_HELLO_NATIVE_APPKIT:0);
 if(q->op==RHG_WINE_POLL){
  index=-1;uint64_t first=UINT64_MAX;
  for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++)if(state.windows[i].pid==pid){RHGWineNode*n=self.nodes[key(pid,state.windows[i].hwnd)];if(n&&RHGWineInputFirst(&n->queue)<first){first=RHGWineInputFirst(&n->queue);index=(int)i;}}
  if(index<0&&self.activePID==pid)index=state.active;
  if(index>=0){RHGWineWindow*w=&state.windows[index];RHGWineNode*n=self.nodes[key(pid,w->hwnd)];reply->frameID=w->hwnd;reply->configurationGeneration=w->generation;reply->surfaceID=w->context;if(w->kind==RHG_WINE_BITMAP)reply->pointerAssociated=1;
   BOOL sourceGeometry=[self.sourceGeometryPeers containsObject:@(pid)];
   reply->logicalWidth=RHGWindowRendererKind(w->kind)&&!sourceGeometry?self.size.width:w->width;reply->logicalHeight=RHGWindowRendererKind(w->kind)&&!sourceGeometry?self.size.height:w->height;
   uint64_t before=UINT64_MAX;
   for(unsigned i=0;i<RHG_WINE_MAX_WINDOWS;i++)if((int)i!=index&&state.windows[i].pid==pid){RHGWineNode*other=self.nodes[key(pid,state.windows[i].hwnd)];if(other)before=MIN(before,RHGWineInputFirst(&other->queue));}
   reply->eventCount=RHGWineInputPopBefore(&n->queue,reply->events,RHG_MAX_EVENTS,before);
  }else{reply->frameID=0;reply->eventCount=0;}
 }
 return RHG_OK;
}
@end
