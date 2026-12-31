// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import QuartzCore

private final class HeroTransitionContainer:NSView {override var isFlipped:Bool{true}}
@MainActor private final class HeroTransitionTick:NSObject {
  weak var lease:GameHeroTransitionLease?
  @objc func tick(_ link:CADisplayLink){lease?.advance(at:link.targetTimestamp)}
}

/// Moves the real views, rather than setting their final AppKit frames while
/// separately animating an obsolete render-server tree after reparenting.
@MainActor final class GameHeroTransitionLease {
  enum State:String {case captured,mounted,expanding,expanded,contracting,restored,discarded}
  let gameID:String
  var onCancel:(()->Void)?,onActivate:(()->Void)?,onMove:((Int)->Void)?
  var onTimeline:((Double,Double)->Void)?,onFrame:(()->Void)?
  private(set) var state:State = .captured
  private(set) var hero:NSView?,sourceOwner:NSView?
  weak var primary:NSButton?
  private var originalParent:NSView?
  private weak var originalWindow:NSWindow?,sourceSurface:NSView?
  private var surfaceAlpha:CGFloat=1
  private let originalFrame:CGRect,originalIndex:Int,isCurrent:()->Bool
  private var layoutHero:((CGSize)->Void)?,layers:(()->[CALayer])?,prepareLoading:(()->Void)?,geometryOwnership:((Bool)->Void)?
  private var prepareResting:(()->CGRect)?,beginResting:((Double,Double)->Void)?
  private var reverseCompletion:((Bool)->Void)?,restorationFrame:CGRect?
  private var beginLoading:((Double,Double)->Void)?,showFailure:((@escaping()->Void)->Void)?
  private var restored:(()->Void)?,discarded:(()->Void)?
  private var fadeViews:[NSView],alphaValues:[CGFloat]
  private var container=HeroTransitionContainer(),clip=CAShapeLayer(),clipRect=CGRect.zero
  private var displayLink:CADisplayLink?,tickTarget:HeroTransitionTick?
  private let displayTicksEnabled:Bool
  private var deadlineWork:DispatchWorkItem?,transitionID=UUID()
  private var plannedBegin:Double=0,plannedEnding:Double=0,fixedEnding:Double?
  private var targetFrame:CGRect?,ending:Double=0,requestedStart:Double?,notifyTimeline=false,hasStarted=false,loadingOnStart=false
  private(set) var lastDuration:Double=0,timelineBegin:Double=0
  private struct ViewFrame {let view:NSView,from:CGRect,to:CGRect}
  private struct LayerFrame {let layer:CALayer,fromPosition:CGPoint,toPosition:CGPoint,fromBounds:CGRect,toBounds:CGRect}
  private var expansionWaiters=[()->Void]()
  private var views=[ViewFrame](),customLayers=[LayerFrame](),fadeFrom=[CGFloat](),surfaceFrom:CGFloat=1,surfaceTo:CGFloat=0,fadeTo=[CGFloat](),clipFrom=CGRect.zero,clipTo=CGRect.zero
  func cancelRequested(){if active{onCancel?()}}
  func activateRequested(){if active{onActivate?()}}
  func moveRequested(_ step:Int){if active{onMove?(step)}}
  func acceptsWindow(_ window:NSWindow?)->Bool{window==nil || window===originalWindow}
  var active:Bool{[.captured,.mounted,.expanding,.expanded,.contracting].contains(state)}
  init(gameID:String,hero:NSView,owner:NSView,primary:NSButton,fadeViews:[NSView],isCurrent:@escaping()->Bool,
       layers:@escaping()->[CALayer],layout:@escaping(CGSize)->Void,prepareLoading:@escaping()->Void={},geometryOwnership:@escaping(Bool)->Void={_ in},loading:@escaping(Double,Double)->Void,resting:(()->CGRect)?=nil,restingStarted:((Double,Double)->Void)?=nil,
       failure:@escaping(@escaping()->Void)->Void,onRestore:@escaping()->Void,onDiscard:@escaping()->Void,displayTicksEnabled:Bool=true){
    self.gameID=gameID;self.hero=hero;sourceOwner=owner;self.primary=primary
    originalParent=hero.superview;originalWindow=hero.window;originalFrame=hero.frame
    originalIndex=hero.superview?.subviews.firstIndex(where:{$0===hero}) ?? 0
    var ancestor=hero.superview
    while let view=ancestor{if view.identifier?.rawValue=="ready.page.surface"{sourceSurface=view;surfaceAlpha=view.alphaValue;break};ancestor=view.superview}
    self.fadeViews=fadeViews;alphaValues=fadeViews.map(\.alphaValue);self.isCurrent=isCurrent
    self.layers=layers;layoutHero=layout;self.prepareLoading=prepareLoading;self.geometryOwnership=geometryOwnership;self.prepareResting=resting;beginResting=restingStarted;beginLoading=loading;showFailure=failure;restored=onRestore;discarded=onDiscard
    self.displayTicksEnabled=displayTicksEnabled
  }
  @discardableResult func mount(in host:NSView)->Bool{
    guard state == .captured,let hero,let window=originalWindow,host.window===window,hero.window===window,isCurrent()else{return false}
    let frame=host.convert(hero.bounds,from:hero),visible=host.convert(hero.visibleRect,from:hero)
    CATransaction.begin();CATransaction.setDisableActions(true)
    container.frame=host.bounds;container.autoresizingMask=[.width,.height];container.wantsLayer=true
    host.addSubview(container,positioned:.below,relativeTo:host.subviews.first)
    clip.frame=container.layer?.bounds ?? container.bounds;clipRect=container.convert(visible,from:host)
    clip.path=CGPath(rect:container.convertToLayer(clipRect),transform:nil);container.layer?.mask=clip
    hero.removeFromSuperview();container.addSubview(hero);hero.frame=container.convert(frame,from:host);hero.layoutSubtreeIfNeeded()
    CATransaction.commit();state = .mounted;return true
  }
  private func descendants(_ view:NSView)->[NSView]{[view]+view.subviews.flatMap{descendants($0)}}
  func expand(to frame:CGRect,duration:Double=0.32,start:Double?=nil){
    guard state == .mounted else{return};animate(to:frame,duration:duration,startLoading:true,start:start)
  }
  private func animate(to frame:CGRect,duration:Double,startLoading:Bool,start:Double?=nil,until deadline:Double?=nil){
    guard let hero,active else{return}
    stopTicks();targetFrame=frame
    let originals=descendants(hero).map{($0,$0.frame)}
    let backing=Set(originals.compactMap{$0.0.layer.map(ObjectIdentifier.init)})
    let originalsLayers=(layers?() ?? []).filter{!backing.contains(ObjectIdentifier($0))}.map{($0,$0.position,$0.bounds)}
    fadeFrom=fadeViews.map(\.alphaValue);fadeTo=fadeViews.map{_ in 0};surfaceFrom=sourceSurface?.alphaValue ?? surfaceAlpha;surfaceTo=0;clipFrom=clipRect;clipTo=container.bounds
    CATransaction.begin();CATransaction.setDisableActions(true)
    geometryOwnership?(false)
    hero.frame=frame;layoutHero?(frame.size)
    if startLoading{prepareLoading?()}
    hero.layoutSubtreeIfNeeded()
    views=originals.map{ViewFrame(view:$0.0,from:$0.1,to:$0.0.frame)}
    customLayers=originalsLayers.map{LayerFrame(layer:$0.0,fromPosition:$0.1,toPosition:$0.0.position,fromBounds:$0.2,toBounds:$0.0.bounds)}
    // AppKit stays the sole owner of its backing-layer geometry. Freeze only
    // our own layout overrides while the saved real view frames interpolate.
    geometryOwnership?(true)
    for entry in views{entry.view.frame=entry.from}
    for entry in customLayers{entry.layer.position=entry.fromPosition;entry.layer.bounds=entry.fromBounds}
    CATransaction.commit()
    let pendingLoading=state == .expanding && timelineBegin==0 && loadingOnStart
    state = .expanding;timelineBegin=0;lastDuration=max(0.001,duration);requestedStart=start
    loadingOnStart=startLoading || pendingLoading;notifyTimeline = !hasStarted
    planDeadline(until:deadline)
    startTicks()
  }
  private func startTicks(){
    guard displayTicksEnabled else{return}
    let target=HeroTransitionTick();target.lease=self;tickTarget=target
    let link=container.displayLink(target:target,selector:#selector(HeroTransitionTick.tick(_:)));displayLink=link;link.add(to:.main,forMode:.common)
  }
  /// A hidden/occluded view can stop receiving display ticks. The launch gate
  /// still reaches the real final geometry, after its animation deadline.
  private func planDeadline(until deadline:Double?=nil){
    fixedEnding=deadline
    plannedBegin=max(CACurrentMediaTime(),requestedStart ?? 0)
    plannedEnding=deadline ?? plannedBegin+lastDuration
    queueDeadline(at:plannedEnding)
  }
  private func queueDeadline(at deadline:Double){
    deadlineWork?.cancel()
    let id=transitionID
    let work=DispatchWorkItem{[weak self]in MainActor.assumeIsolated{
      guard let self,self.transitionID==id,self.state == .expanding || self.state == .contracting else{return}
      guard self.isCurrent()else{self.finish(restoring:false);return}
      if self.timelineBegin==0{self.advance(at:self.plannedBegin)}
      guard self.transitionID==id,self.state == .expanding || self.state == .contracting else{return}
      let now=CACurrentMediaTime()
      if let fixed=self.fixedEnding,now>=fixed{self.advance(at:max(now,self.ending))}
      else if now<self.ending{self.queueDeadline(at:self.ending)}else{self.advance(at:now)}
    }}
    deadlineWork=work
    DispatchQueue.main.asyncAfter(deadline:.now()+max(0,deadline-CACurrentMediaTime()),execute:work)
  }
  /// New return pages use a fresh real hero. No view/image is retained in play.
  func setExpanded(to frame:CGRect){
    guard state == .mounted,let hero else{return}
    CATransaction.begin();CATransaction.setDisableActions(true)
    geometryOwnership?(false);hero.frame=frame;layoutHero?(frame.size);hero.layoutSubtreeIfNeeded()
    fadeViews.forEach{$0.alphaValue=0};sourceSurface?.alphaValue=0
    clipRect=container.bounds;container.layer?.mask=nil
    CATransaction.commit();state = .expanded;hasStarted=true;targetFrame=frame
  }
  @discardableResult func reverse(duration:Double=0.32,onStart:((Double,Double)->Void)?=nil,completion:@escaping(Bool)->Void)->Bool{
    guard active,state != .captured,state != .contracting,let parent=originalParent,parent.window===originalWindow,isCurrent()else{return false}
    expansionWaiters.removeAll();reverseCompletion=completion;onTimeline=onStart
    prepareReverse(duration:duration,notify:true);return true
  }
  private func prepareReverse(duration:Double,notify:Bool,until deadline:Double?=nil){
    guard let hero,let parent=originalParent else{return}
    stopTicks();targetFrame=container.bounds
    let originals=descendants(hero).map{($0,$0.frame)}
    let backing=Set(originals.compactMap{$0.0.layer.map(ObjectIdentifier.init)})
    let originalsLayers=(layers?() ?? []).filter{!backing.contains(ObjectIdentifier($0))}.map{($0,$0.position,$0.bounds)}
    fadeFrom=fadeViews.map(\.alphaValue);fadeTo=alphaValues;surfaceFrom=sourceSurface?.alphaValue ?? surfaceAlpha;surfaceTo=surfaceAlpha;clipFrom=clipRect
    CATransaction.begin();CATransaction.setDisableActions(true);geometryOwnership?(false)
    let resting=prepareResting?() ?? originalFrame;restorationFrame=resting
    hero.frame=container.convert(resting,from:parent);hero.layoutSubtreeIfNeeded()
    views=originals.map{ViewFrame(view:$0.0,from:$0.1,to:$0.0.frame)}
    customLayers=originalsLayers.map{LayerFrame(layer:$0.0,fromPosition:$0.1,toPosition:$0.0.position,fromBounds:$0.2,toBounds:$0.0.bounds)}
    let visible=parent.visibleRect.intersection(resting)
    clipTo=visible.isNull ? .zero:container.convert(visible,from:parent)
    geometryOwnership?(true)
    for entry in views{entry.view.frame=entry.from}
    for entry in customLayers{entry.layer.position=entry.fromPosition;entry.layer.bounds=entry.fromBounds}
    clip.path=CGPath(rect:container.convertToLayer(clipRect),transform:nil);container.layer?.mask=clip
    CATransaction.commit();state = .contracting;timelineBegin=0;lastDuration=max(0.001,duration);requestedStart=nil;loadingOnStart=false;notifyTimeline=notify
    planDeadline(until:deadline)
    startTicks()
  }
  /// Also exercised deterministically by the owned fixture. First display tick
  /// establishes the shared clock with the source still in its original place.
  func advance(at time:Double){
    guard state == .expanding || state == .contracting,hero != nil else{return}
    if timelineBegin==0{
      timelineBegin=max(time,requestedStart ?? time);ending=timelineBegin+lastDuration
      if fixedEnding==nil{plannedEnding=ending}
      queueDeadline(at:fixedEnding ?? ending)
      if loadingOnStart{beginLoading?(lastDuration,timelineBegin)}
      if state == .contracting{beginResting?(lastDuration,timelineBegin)}
      if notifyTimeline{hasStarted=true;onTimeline?(timelineBegin,lastDuration)}
    }
    let linear=time>=ending ? 1:min(1,max(0,(time-timelineBegin)/lastDuration)),progress=CGFloat(linear*linear*(3-2*linear))
    func mix(_ a:CGFloat,_ b:CGFloat)->CGFloat{a+(b-a)*progress}
    func rect(_ a:CGRect,_ b:CGRect)->CGRect{CGRect(x:mix(a.minX,b.minX),y:mix(a.minY,b.minY),width:mix(a.width,b.width),height:mix(a.height,b.height))}
    CATransaction.begin();CATransaction.setDisableActions(true)
    for entry in views{entry.view.frame=rect(entry.from,entry.to)}
    hero?.layoutSubtreeIfNeeded()
    for entry in customLayers{entry.layer.position=CGPoint(x:mix(entry.fromPosition.x,entry.toPosition.x),y:mix(entry.fromPosition.y,entry.toPosition.y));entry.layer.bounds=rect(entry.fromBounds,entry.toBounds)}
    for(index,view)in fadeViews.enumerated(){view.alphaValue=mix(fadeFrom[index],fadeTo[index])}
    sourceSurface?.alphaValue=mix(surfaceFrom,surfaceTo)
    clipRect=rect(clipFrom,clipTo);clip.path=CGPath(rect:container.convertToLayer(clipRect),transform:nil)
    CATransaction.commit();onFrame?()
    if linear>=1{
      if state == .contracting{
        let done=reverseCompletion;reverseCompletion=nil
        let valid=restoreIfValid();if !valid{finish(restoring:false)}
        done?(valid);return
      }
      state = .expanded;stopTicks();container.layer?.mask=nil;geometryOwnership?(false)
      hero?.needsLayout=true;hero?.layoutSubtreeIfNeeded();views.removeAll();customLayers.removeAll()
      let waiting=expansionWaiters,id=transitionID;expansionWaiters.removeAll()
      if !waiting.isEmpty{DispatchQueue.main.async{[weak self]in
        guard let self,self.transitionID==id,self.state == .expanded,self.isCurrent()else{return}
        for callback in waiting{
          guard self.transitionID==id,self.state == .expanded,self.isCurrent()else{break}
          callback()
        }
      }}
    }
  }
  // Detaching the detail page invalidates its animation callbacks. A retry
  // must start a fresh splash instead of waiting for a discarded timeline.
  var canRestartLoading: Bool {
    active && state != .contracting && originalWindow != nil &&
      originalParent?.window === originalWindow && isCurrent()
  }
  func whenExpanded(_ completion:@escaping()->Void){
    guard active,isCurrent()else{return}
    if state == .expanded{completion()}else if active{expansionWaiters.append(completion)}
  }
  private func stopTicks(){displayLink?.invalidate();displayLink=nil;tickTarget=nil;deadlineWork?.cancel();deadlineWork=nil;transitionID=UUID()}
  func resize(to frame:CGRect){
    guard active,state != .captured,state != .mounted else{return}
    let parentBounds=container.superview?.bounds ?? container.frame
    guard targetFrame != frame || container.frame != parentBounds else{return}
    CATransaction.begin();CATransaction.setDisableActions(true);container.frame=parentBounds;clip.frame=container.layer?.bounds ?? container.bounds;CATransaction.commit()
    let deadline=fixedEnding ?? (timelineBegin>0 ? ending:plannedEnding)
    if state == .contracting{prepareReverse(duration:timelineBegin>0 ? max(0.001,deadline-CACurrentMediaTime()):lastDuration,notify:timelineBegin==0 && notifyTimeline,until:deadline)}
    else if state == .expanding{animate(to:frame,duration:timelineBegin>0 ? max(0.001,deadline-CACurrentMediaTime()):lastDuration,startLoading:false,until:deadline)}
    else{CATransaction.begin();CATransaction.setDisableActions(true);hero?.frame=frame;layoutHero?(frame.size);hero?.layoutSubtreeIfNeeded();CATransaction.commit();targetFrame=frame}
  }
  func restartLoading(){
    guard active else{return}
    if let targetFrame{animate(to:targetFrame,duration:state == .expanding && timelineBegin>0 ? max(0.08,ending-CACurrentMediaTime()):0.18,startLoading:true)}else{beginLoading?(0.18,CACurrentMediaTime())}
  }
  func fail(retry:@escaping()->Void){
    guard active else{return};loadingOnStart=false;showFailure?(retry)
    if state == .expanding,let targetFrame{animate(to:targetFrame,duration:timelineBegin>0 ? max(0.08,ending-CACurrentMediaTime()):lastDuration,startLoading:false)}
  }
  @discardableResult func restoreIfValid()->Bool{
    if state == .restored{return true}
    guard active,let hero,let originalParent,let window=originalWindow,originalParent.window===window,isCurrent()else{return false}
    stopTicks();geometryOwnership?(false)
    CATransaction.begin();CATransaction.setDisableActions(true);hero.removeFromSuperview()
    let siblings=originalParent.subviews
    if originalIndex<siblings.count{originalParent.addSubview(hero,positioned:.below,relativeTo:siblings[originalIndex])}else{originalParent.addSubview(hero)}
    hero.frame=restorationFrame ?? originalFrame;sourceSurface?.alphaValue=surfaceAlpha
    for(index,view)in fadeViews.enumerated(){view.alphaValue=alphaValues[index]}
    CATransaction.commit();state = .restored;restored?();releaseOwnership();return true
  }
  func finish(restoring:Bool=true){
    guard active else{return}
    let done=reverseCompletion;reverseCompletion=nil
    if restoring,restoreIfValid(){done?(false);return}
    stopTicks();geometryOwnership?(false);hero?.removeFromSuperview();state = .discarded;discarded?();releaseOwnership();done?(false)
  }
  private func releaseOwnership(){
    container.layer?.mask=nil;container.removeFromSuperview();hero=nil;sourceOwner=nil;originalParent=nil;sourceSurface=nil;primary=nil
    layoutHero=nil;layers=nil;prepareResting=nil;beginResting=nil;reverseCompletion=nil;prepareLoading=nil;geometryOwnership=nil;beginLoading=nil;showFailure=nil;restored=nil;discarded=nil;onCancel=nil;onActivate=nil;onMove=nil;onTimeline=nil;onFrame=nil;expansionWaiters.removeAll();fadeViews.removeAll();alphaValues.removeAll();views.removeAll();customLayers.removeAll()
  }
}
