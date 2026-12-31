// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import QuartzCore
import LauncherCore

/// A full-content page may inherit the launcher background instead of drawing a panel.
protocol ReadyPageTransparentContent {}
/// Detail heroes extend from the dock to the window edges.
protocol ReadyPageEdgeToEdgeContent {}
protocol ReadyPageViewportFillingContent {var minimumPageHeight:CGFloat{get}}
/// This page owns wheel deltas directly; AppKit never starts elastic scrolling.
protocol ReadyPageBoundedScrollingContent {}
protocol ReadyPageCancellationPolicy {var canCancelPage:Bool{get}}
@MainActor protocol ReadyPageMenuCancellation: AnyObject {
  func dismissOpenMenu(focused: NSView) -> Bool
}

struct ReadyPageTab {
  let id:String
  let title:String
  let action:()->Void
  init(id:String,title:String,action:@escaping()->Void){self.id=id;self.title=title;self.action=action}
}
private func pageColor(_ hex:Int)->NSColor {
  let gray=(0.2126*CGFloat((hex>>16)&255)+0.7152*CGFloat((hex>>8)&255)+0.0722*CGFloat(hex&255))/255
  return NSColor(srgbRed:gray,green:gray,blue:gray,alpha:1)
}
private final class DetailClipView:NSClipView {
  private func bounded(_ rect:NSRect)->NSRect{
    guard let documentView else{return NSRect(origin:.zero,size:rect.size)}
    let document=documentView.frame
    var result=rect
    result.origin.x=min(max(document.minX,rect.minX),max(document.minX,document.maxX-rect.width))
    result.origin.y=min(max(document.minY,rect.minY),max(document.minY,document.maxY-rect.height))
    return result
  }
  override func constrainBoundsRect(_ proposedBounds:NSRect)->NSRect{bounded(proposedBounds)}
  override func setBoundsOrigin(_ newOrigin:NSPoint){super.setBoundsOrigin(bounded(NSRect(origin:newOrigin,size:bounds.size)).origin)}
  override func scroll(to newOrigin:NSPoint){
    CATransaction.begin();CATransaction.setDisableActions(true)
    super.scroll(to:bounded(NSRect(origin:newOrigin,size:bounds.size)).origin)
    CATransaction.commit()
  }
}
private final class DetailScrollView:NSScrollView {
  override init(frame:NSRect){
    super.init(frame:frame)
    contentView=DetailClipView(frame:contentView.frame)
    verticalScrollElasticity = .none;horizontalScrollElasticity = .none
  }
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  override func scrollWheel(with event:NSEvent){
    let clip=contentView
    var origin=clip.bounds.origin
    let dx=event.scrollingDeltaX,dy=event.scrollingDeltaY
    guard dx.isFinite,dy.isFinite else{return}
    if hasHorizontalScroller{origin.x -= dx*(event.hasPreciseScrollingDeltas ? 1:horizontalLineScroll)}
    let delta=dy*(event.hasPreciseScrollingDeltas ? 1:verticalLineScroll)
    origin.y += documentView?.isFlipped == true ? -delta:delta
    // Include phase/momentum events, but never call AppKit's elastic helper.
    clip.scroll(to:clip.constrainBoundsRect(NSRect(origin:origin,size:clip.bounds.size)).origin)
    reflectScrolledClipView(clip)
  }
}
private final class PageSurface:NSView {
  var tracksSection = false
  var retiring = false
  var departingMarker: ReadyListIndicator?
  override func viewWillMove(toWindow window:NSWindow?) {
    if window == nil { departingMarker?.clear(); departingMarker = nil }
    super.viewWillMove(toWindow:window)
  }
  var changed:(()->Void)?
  weak var headerScrollTarget:NSView?
  var chromePassthroughHeight: CGFloat = 84
  var railHandlesScrolling = false
  private var reportedSize=NSSize.zero
  override var isFlipped:Bool{true}
  override func layout(){super.layout();if reportedSize != bounds.size{reportedSize=bounds.size;changed?()}}
  override func hitTest(_ point:NSPoint)->NSView?{
    guard !retiring else { return nil }
    let local=convert(point,from:superview)
    if local.y < 84, let canvas = superview as? MetalCanvas, canvas.section == .settings {
      let layout = SectionHeaderLayout(width:bounds.width,playback:canvas.webApps.playback != nil)
      if layout.controls.contains(local) && !layout.back.contains(local) { return nil }
    }
    if bounds.contains(local),local.y<chromePassthroughHeight{
      // Toolbar clicks belong to the real canvas. A wheel gesture can still
      // scroll the page beneath it without introducing another event monitor.
      return !railHandlesScrolling && NSApp.currentEvent?.type == .scrollWheel ? headerScrollTarget:nil
    }
    return super.hitTest(point)
  }
  override func mouseDown(with event:NSEvent){}
}
private final class PageDocument:NSView{
  var reservedTop:CGFloat=0
  override var isFlipped:Bool{true}
  override func scrollToVisible(_ rect:NSRect)->Bool{
    guard reservedTop>0,let clip=superview as?NSClipView,clip.documentView===self else{return super.scrollToVisible(rect)}
    let visible=clip.documentVisibleRect,old=clip.bounds.origin
    var origin=old
    let usable=max(0,visible.height-reservedTop)
    if rect.height>usable || rect.minY<visible.minY+reservedTop{origin.y=rect.minY-reservedTop}
    else if rect.maxY>visible.maxY{origin.y += rect.maxY-visible.maxY}
    if rect.minX<visible.minX{origin.x += rect.minX-visible.minX}
    else if rect.maxX>visible.maxX{origin.x += rect.maxX-visible.maxX}
    let limited=clip.constrainBoundsRect(NSRect(origin:origin,size:clip.bounds.size))
    clip.scroll(to:limited.origin);enclosingScrollView?.reflectScrolledClipView(clip)
    return clip.bounds.origin != old
  }
}
private final class SettingsNavigationSurface: NSView {
  override var isFlipped: Bool { true }
  override func hitTest(_ point: NSPoint) -> NSView? {
    guard let target = super.hitTest(point), target !== self else { return nil }
    return target
  }
}

private struct SettingsPageGeometry {
  let inset, top, sidebarWidth, detailX, detailWidth, height: CGFloat
  let rowStep: CGFloat

  init(_ viewport: NSRect, categories: Int) {
    inset = max(18, min(96, floor(viewport.width * 0.075)))
    top = max(viewport.width < 590 ? 92 : 84, min(132, floor(viewport.height * 0.14)))
    let inner = max(0, viewport.width - 2 * inset)
    sidebarWidth = max(0, min(inner * 0.4, max(138, min(286, floor(inner * 0.27)))))
    detailX = inset + sidebarWidth + min(34, inner * 0.055)
    detailWidth = max(0, viewport.width - inset - detailX)
    height = max(0, viewport.height - top - min(20, viewport.height * 0.03))
    rowStep = max(47, min(64, floor((height + 3) / CGFloat(max(1, categories)))))
  }
}

private final class PageActionButton:NSButton, DisplayButtonAppearance {
  var role:ReadyDialogRole = .normal
  var requestID:UUID?
  var navigationID:UUID?
  private var hover=false
  private var labelFont:NSFont{.systemFont(ofSize:14,weight:.semibold)}
  var displayButtonColors: (fill: NSColor, text: NSColor, radius: Double) {
    let look = ReadyControlStyle.look(role)
    return (look.fill, look.text, Double(bounds.height / 2))
  }
  var displayButtonBorder: NSColor? { ReadyControlStyle.look(role).border }
  var displayButtonPicked: NSColor? { ReadyControlStyle.look(role, picked: true).fill }
  override var intrinsicContentSize:NSSize {
    let measured=(title as NSString).size(withAttributes:[.font:labelFont])
    return NSSize(width:ceil(measured.width)+28,height:max(32,ceil(measured.height)+12))
  }
  override var acceptsFirstResponder:Bool{isEnabled}
  override func becomeFirstResponder()->Bool{needsDisplay=true;return super.becomeFirstResponder()}
  override func resignFirstResponder()->Bool{needsDisplay=true;return super.resignFirstResponder()}
  override func updateTrackingAreas(){
    trackingAreas.forEach(removeTrackingArea)
    addTrackingArea(NSTrackingArea(rect:bounds,options:[.mouseEnteredAndExited,.activeAlways,.inVisibleRect],owner:self,userInfo:nil))
    super.updateTrackingAreas()
  }
  override func mouseEntered(with event:NSEvent){hover=true;needsDisplay=true}
  override func mouseExited(with event:NSEvent){hover=false;needsDisplay=true}
  override func resetCursorRects(){super.resetCursorRects();addCursorRect(bounds,cursor:isEnabled ? .pointingHand:.arrow)}
  override func draw(_ dirtyRect:NSRect){
    guard let context=NSGraphicsContext.current?.cgContext else{return}
    ReadyControlStyle.button(title,role:role,font:labelFont,in:bounds,enabled:isEnabled,hovered:hover,down:isHighlighted,
                             focused:window?.firstResponder===self,context:context)
  }
}

/// Nonmodal main-content pages. Sidebar/topbar outside the page rectangle keep
/// their native event/focus routing; no window, shade or keyboard monitor exists.
final class ReadyPagePresenter:NSObject {
  private struct Request {
    let id:UUID
    let title:String
    let message:String
    let content:NSView?
    var actions:[ReadyDialogAction]
    let onCancel:(()->Void)?
    let completion:(Int)->Void
  }
  private let windowProvider:()->NSWindow?
  private let hostProvider:()->NSView?
  private var active:Request?
  private var finishing:Request?
  private var keepFinishing=false
  private var silentFinishing=Set<UUID>()
  private var page:PageSurface?
  private var scroll:NSScrollView?
  private var document:PageDocument?
  private var messageLabel:NSTextField?
  private var titleLabel:NSTextField?
  private var noticeLabel:NSTextField?
  private var navigationLabel:NSTextField?
  // Keep the frame of Settings mounted across a synchronous category change.
  // The retired document is never exported or used for navigation.
  private var settingsHandoff: (page:PageSurface, scroll:NSScrollView)?
  private let detailMotion = SettingsDetailTransition()
  private var settingsHeader: NSView?
  private var settingsTitle: NSTextField?
  private var focusSidebarOnAttach = false
  private var settingsBackButton: ReadySettingsTabButton?
  private var settingsTabButtons: [ReadySettingsTabButton]=[]
  private var settingsNavigation = false
  private(set) var settingsListFocus: String?
  private var systemView: ReadySystemSummary?
  private var lastSystemInfo: SettingsSystemInfo?
  var systemInfoReader: @Sendable () -> SettingsSystemInfo = { SettingsSystemInfo.read() }
  @MainActor var displayedSummary: DisplayPageProjection? {
    showingSettingsList ? systemView?.capture() : nil
  }
  @MainActor func refreshSystemInfo() {
    if showingSettingsList { systemView?.refresh() }
  }
  var showingSettingsList: Bool {
    settingsNavigation && selected == nil && active != nil && settingsRootID == active?.id
  }
  private var socialNavigation = false
  private var socialHeader: ReadySocialNavigation?
  private var socialIndicatorOrigin: CGRect?
  var displaySocialNavigation: NSView? { active != nil ? socialHeader : nil }

  private var settingsRootID: UUID?
  /// The section that a page of its own, such as the shared engines, belongs to.
  private var settingsParent: (() -> Void)?
  private struct SettingsPosition { let scrollTop: CGFloat; let focus: Int? }
  private var settingsPositions: [String: SettingsPosition]=[:]
  private var tabScroll:NSScrollView?
  private var tabDocument:NSView?
  private var backButton:PageActionButton?
  private var tabButtons=[PageActionButton]()
  private var actionButtons=[PageActionButton]()
  private var navigationTitle=""
  private var tabs=[ReadyPageTab]()
  private var selected:String?
  private var onBack:(()->Void)?
  private var trailingAccessory:NSView?
  private var inlineNotice:String?
  private var navigationID=UUID(),revision=UUID()
  private var observer:NSObjectProtocol?,focusObserver:NSObjectProtocol?
  private weak var lastFocusedView:NSView?
  private var layoutScheduled=false,layingOut=false
  private weak var pendingFocus:NSView?
  private weak var previousResponder:NSResponder?
  private var changeDepth=0,landingPending=false
  var onNeedsLanding:(()->Void)?
  var onDisplayProjectionChanged: (() -> Void)?
  var canNavigate:(()->Bool)?
  /// Page Up and Page Down on Social walk its sections and then the header.
  var onStepHeader:((Int)->Void)?
  var isPresenting:Bool{active != nil || finishing != nil}

  init(window:@escaping()->NSWindow?,host:@escaping()->NSView?){windowProvider=window;hostProvider=host}
  deinit{for item in [observer,focusObserver].compactMap({$0}){NotificationCenter.default.removeObserver(item)}}
  func configureNavigation(title:String,tabs:[ReadyPageTab],selected:String?,onBack:(()->Void)?=nil,
    trailingAccessory:NSView?=nil,settings:Bool=false,social:Bool=false,settingsFocus:String?=nil){
    precondition(Thread.isMainThread)
    if settingsHandoff != nil && (!settings || self.tabs.map(\.id) != tabs.map(\.id)) {
      discardSettingsHandoff()
    }
    navigationTitle=title;self.tabs=tabs;self.selected=selected;self.onBack=onBack;self.trailingAccessory=trailingAccessory;navigationID=UUID()
    settingsNavigation=settings;settingsRootID=nil;settingsParent=nil
    settingsListFocus = settings && selected == nil ? (settingsFocus ?? tabs.first?.id) : nil
    socialNavigation=social
    if !settings { settingsPositions.removeAll() }
    if let handoff = settingsHandoff, let selected, settingsPositions[selected] == nil,
       let index = tabs.firstIndex(where:{ $0.id == selected }), settingsTabButtons.indices.contains(index) {
      MainActor.assumeIsolated {
        guard animatesDetails(in:handoff.page) else { return }
        (tabDocument as? ReadyListDocument)?.markSelection(settingsTabButtons[index])
        detailMotion.prepare(handoff.scroll)
      }
    }
    if page != nil{buildNavigation();scheduleLayout()}
  }
  @discardableResult func present(title:String,message:String,content:NSView?,actions:[ReadyDialogAction],
    onCancel:(()->Void)?=nil,completion:@escaping(Int)->Void)->UUID {
    precondition(Thread.isMainThread)
    let request=Request(id:UUID(),title:title,message:message,content:content,actions:actions,onCancel:onCancel,completion:completion)
    let intent=UUID();revision=intent
    changeDepth+=1;defer{changeDepth-=1;flushLanding()}
    removeFinishingSilently()
    if active != nil{finish(cancelIndex,notify:true,cancelled:true,landing:false)}
    // A cancellation completion may itself choose a newer page. The newest
    // explicit present wins; the former page is never called a second time.
    guard revision==intent else{return request.id}
    active=request;inlineNotice=nil;landingPending=false
    if settingsNavigation, settingsRootID == nil { settingsRootID=request.id }
    attach()
    onDisplayProjectionChanged?()
    return request.id
  }
  func attach(){
    precondition(Thread.isMainThread)
    guard page==nil,let request=active,let host=hostProvider(),windowProvider() != nil else{return}
    let handoff = settingsHandoff
    settingsHandoff = nil
    let surface: PageSurface
    if let handoff {
      surface = handoff.page
    } else {
      previousResponder=windowProvider()?.firstResponder
      surface=PageSurface(frame:pageRect(host.bounds))
      surface.identifier=NSUserInterfaceItemIdentifier("ready.page.surface")
      surface.autoresizingMask=[.width,.height]
      surface.appearance=NSAppearance(named:.darkAqua)
      surface.wantsLayer=true
      surface.layer?.zPosition=90
      host.addSubview(surface)
      surface.changed={[weak self]in self?.scheduleLayout()}
    }
    configureSurface(surface,content:request.content)
    page=surface
    let title=NSTextField(wrappingLabelWithString:request.title);title.font = .systemFont(ofSize:25,weight:.bold);title.textColor = .white
    titleLabel=title
    let notice=NSTextField(wrappingLabelWithString:"");notice.font = .systemFont(ofSize:13,weight:.medium);notice.textColor = .white
    notice.isSelectable=true;noticeLabel=notice
    let scroll:NSScrollView=request.content is ReadyPageBoundedScrollingContent ? DetailScrollView(frame:.zero):NSScrollView()
    scroll.identifier=NSUserInterfaceItemIdentifier("ready.page.scroll")
    scroll.contentView.drawsBackground=false
    scroll.drawsBackground=false;scroll.hasVerticalScroller=true;scroll.autohidesScrollers=true;scroll.scrollerStyle = .overlay;scroll.automaticallyAdjustsContentInsets=false;scroll.contentInsets=NSEdgeInsets(top:0,left:0,bottom:0,right:0)
    scroll.verticalScrollElasticity = .none;scroll.horizontalScrollElasticity = .none
    scroll.scrollerInsets=NSEdgeInsets(top:84,left:0,bottom:0,right:0)
    surface.headerScrollTarget=scroll.contentView
    let document=PageDocument();document.reservedTop=84;document.identifier=NSUserInterfaceItemIdentifier("ready.page.document")
    document.addSubview(title);document.addSubview(notice)
    let message=NSTextField(wrappingLabelWithString:request.message);message.font = .systemFont(ofSize:14);message.textColor=ReadyControlStyle.note;message.isSelectable=true
    document.addSubview(message);messageLabel=message
    if let content=request.content{document.addSubview(content)}
    scroll.documentView=document
    if handoff != nil { surface.addSubview(scroll, positioned:.below, relativeTo:settingsHeader) }
    else { surface.addSubview(scroll) }
    self.scroll=scroll;self.document=document
    actionButtons=request.actions.enumerated().map{index,action in
      let button=PageActionButton(title:action.title,target:self,action:#selector(actionClicked(_:)))
      button.role=action.role;button.tag=index;button.isEnabled=action.enabled;button.requestID=request.id
      button.isBordered=false;button.setButtonType(.momentaryPushIn);button.focusRingType = .none
      document.addSubview(button);return button
    }
    if handoff != nil {
      MainActor.assumeIsolated { updateSettingsNavigation() }
    } else {
      buildNavigation()
    }
    // Both endpoints must have their final geometry before the first frame.
    if settingsNavigation || socialNavigation {
      layoutPage()
      MainActor.assumeIsolated { bindSection(surface) }
    }
    if showingSettingsList, let row = settingsListRow { windowProvider()?.makeFirstResponder(row) }
    if let handoff {
      MainActor.assumeIsolated {
        detailMotion.replace(handoff.scroll,with:scroll,animated:animatesDetails(in:surface))
      }
    }
    if let content=request.content,content is ReadyDialogContentSizing {
      let requestID=request.id
      observer=NotificationCenter.default.addObserver(forName:.readyDialogContentLayoutChanged,object:content,queue:.main){[weak self] notification in
        guard let self,self.active?.id==requestID else{return}
        self.scheduleLayout(focus:notification.userInfo?["focus"]as?NSView)
      }
    }
    focusObserver=NotificationCenter.default.addObserver(forName:NSWindow.didUpdateNotification,object:windowProvider(),queue:.main){[weak self]_ in self?.revealChangedFocus()}
    scheduleLayout()
    let requestID=request.id
    DispatchQueue.main.async{[weak self]in
      guard let self,self.active?.id==requestID,let surface=self.page,let window=self.windowProvider()else{return}
      window.recalculateKeyViewLoop() // Standard window loop, never a closed modal cycle.
      self.layoutPage()
      // Home owns initial focus. Its first document control closes the
      // running game, so selecting it asynchronously would turn A into Quit.
      if surface.railHandlesScrolling || request.content is WebAppPage { return }
      if self.showingSettingsList { return }
      if let header = self.socialHeader {
        window.makeFirstResponder(header)
        return
      }
      let controls=self.controls(in:self.settingsNavigation ? (self.document ?? surface) : surface)
      if self.settingsNavigation, self.focusSidebarOnAttach {
        self.focusSidebarOnAttach = false
        if let current = self.settingsTabButtons.first(where: { button in MainActor.assumeIsolated { button.selected } }) {
          window.makeFirstResponder(current)
          return
        }
      }
      if self.settingsNavigation, self.settingsRootID==requestID, let selected=self.selected,
        let position=self.settingsPositions[selected], let scroll=self.scroll {
        let clip=scroll.contentView
        clip.scroll(to:clip.constrainBoundsRect(clip.bounds.offsetBy(dx:0,dy:position.scrollTop-clip.bounds.minY)).origin)
        scroll.reflectScrolledClipView(clip)
        if let index=position.focus, controls.indices.contains(index) {
          window.makeFirstResponder(controls[index]);self.revealFocusedControl(controls[index])
          return
        }
      }
      if let first=controls.first(where:{($0 as?NSTextField)?.isEditable==true}) ?? controls.first{
        window.makeFirstResponder(first);self.revealFocusedControl(first)
      } else if self.settingsNavigation {
        let current = self.settingsTabButtons.first(where: { button in MainActor.assumeIsolated { button.selected } })
        window.makeFirstResponder(current ?? self.settingsBackButton)
      }
    }
  }
  func isDisplayingContent(_ content:NSView)->Bool{active?.content === content && page?.window != nil}
  func isShowing(_ id:UUID)->Bool{active?.id==id || finishing?.id==id}
  func setActionEnabled(_ id:UUID,index:Int,enabled:Bool){
    defer { onDisplayProjectionChanged?() }
    precondition(Thread.isMainThread)
    guard let request=active ?? finishing,request.id==id,request.actions.indices.contains(index)else{return}
    if active?.id==id{active?.actions[index].enabled=enabled}else{finishing?.actions[index].enabled=enabled}
    if actionButtons.indices.contains(index){actionButtons[index].isEnabled=enabled;actionButtons[index].needsDisplay=true}
  }
  func activatePrimary(_ id:UUID){
    precondition(Thread.isMainThread)
    guard active?.id==id,let request=active,
      let index=request.actions.firstIndex(where:{$0.role == .primary && $0.enabled}),actionButtons.indices.contains(index)else{return}
    actionButtons[index].performClick(nil)
  }
  func showNotice(_ message:String?){
    precondition(Thread.isMainThread)
    guard active != nil || finishing != nil else{return};inlineNotice=message.flatMap{$0.isEmpty ? nil:$0}
    if finishing != nil{keepFinishing=inlineNotice != nil}
    noticeLabel?.stringValue=inlineNotice ?? "";scheduleLayout()
  }
  func dismiss(_ id:UUID){
    precondition(Thread.isMainThread)
    if finishing?.id==id{removeFinishingSilently();return}
    guard active?.id==id else{return};changeDepth+=1
    finish(-1,notify:false,cancelled:false,landing:false)
    changeDepth-=1;landingPending=false
  }
  func cancelCurrent(){
    precondition(Thread.isMainThread)
    if let content=active?.content as?ReadyPageCancellationPolicy,!content.canCancelPage{return}
    if finishing != nil{removeFinishingSilently();return}
    guard active != nil else{return};changeDepth+=1
    finish(cancelIndex,notify:true,cancelled:true,landing:true)
    changeDepth-=1;flushLanding()
  }
  func detachForSession()->[String]{
    precondition(Thread.isMainThread)
    let notices=(active ?? finishing).map{[$0.title+($0.message.isEmpty ? "":": "+$0.message)]} ?? []
    removeFinishingSilently()
    if active != nil{finish(-1,notify:false,cancelled:false,landing:false)}
    landingPending=false;return notices
  }
  private var cancelIndex:Int{active?.actions.firstIndex(where:{$0.role == .cancel && $0.enabled}) ?? -1}
  private func finish(_ index:Int,notify:Bool,cancelled:Bool,landing:Bool,changingCategory:Bool=false){
    // Present sends the single complete model. An empty model between pages
    // would reset the external display's navigation and scroll state.
    defer { if !changingCategory { onDisplayProjectionChanged?() } }
    guard let request=active else{return}
    active=nil
    if notify && !cancelled{finishing=request;keepFinishing=false}else{removeSurface(changingCategory:changingCategory)}
    if notify {
      if cancelled{request.onCancel?()}
      request.completion(index)
    }
    if finishing?.id==request.id {
      let retained=finishing!;finishing=nil
      if keepFinishing{keepFinishing=false;active=retained;scheduleLayout();return}
      removeSurface()
    }
    if landing && silentFinishing.remove(request.id)==nil{landingPending=true}
  }
  /// A primary completion already owns its callback. Navigation/dismiss/detach
  /// inside it remove the old surface without a second onCancel/completion.
  private func removeFinishingSilently(){
    guard let request=finishing else{return}
    silentFinishing.insert(request.id);finishing=nil;keepFinishing=false;removeSurface()
  }
  private func flushLanding(){
    guard changeDepth==0 else{return}
    guard active==nil else{landingPending=false;return}
    if landingPending{landingPending=false;onNeedsLanding?()}
  }
  private func discardSettingsHandoff() {
    guard let handoff = settingsHandoff else { return }
    settingsHandoff = nil
    page = handoff.page
    removeSurface()
  }

  private func removeSurface(changingCategory:Bool=false){
    for item in [observer,focusObserver].compactMap({$0}){NotificationCenter.default.removeObserver(item)}
    observer=nil;focusObserver=nil;lastFocusedView=nil
    pendingFocus=nil;layoutScheduled=false
    if changingCategory, let page, let scroll, let document, settingsHeader != nil {
      // The callback still owns its cancellation and may present another page.
      // Move editing focus off the retired controls before invoking it.
      if let focused = focusedControl(), focused.isDescendant(of:document) {
        let row = MainActor.assumeIsolated { settingsTabButtons.first { $0.selected } }
        windowProvider()?.makeFirstResponder(row ?? hostProvider())
      }
      settingsHandoff = (page,scroll)
      scroll.identifier = .init("ready.settings.outgoing")
      self.page=nil;self.scroll=nil;self.document=nil
      titleLabel=nil;noticeLabel=nil;messageLabel=nil;systemView=nil
      actionButtons=[]
      return
    }
    MainActor.assumeIsolated { detailMotion.finish() }
    page?.changed = nil
    let retiring = MainActor.assumeIsolated { () -> Bool in
      guard let page, page.tracksSection, let canvas = hostProvider() as? MetalCanvas,
            canvas.animatesSections, canvas.sectionPresentation.retire(page) else { return false }
      page.retiring = true
      page.departingMarker = (page.window as? ReadyWindow)?.listFocus.leaveMarker(in:page)
      page.setAccessibilityChildren([])
      if let window = page.window as? ReadyWindow, window.socialHeader === socialHeader {
        window.socialHeader = nil
      }
      canvas.redraw()
      return true
    }
    if !retiring {
      if let document { MainActor.assumeIsolated { Self.flattenCards(in:document,enabled:false) } }
      page?.removeFromSuperview()
      trailingAccessory?.removeFromSuperview()
    }
    page=nil;scroll=nil;document=nil
    messageLabel=nil;titleLabel=nil;noticeLabel=nil;navigationLabel=nil;tabScroll=nil;tabDocument=nil
    actionButtons=[];tabButtons=[];backButton=nil;settingsHeader=nil;settingsTitle=nil
    settingsBackButton=nil;settingsTabButtons=[];socialHeader=nil;systemView=nil
    if let window=windowProvider(){window.recalculateKeyViewLoop();window.makeFirstResponder(previousResponder ?? hostProvider())}
    previousResponder=nil
  }
  private func buildNavigation(){
    guard let document,let request=active else{return}
    settingsHeader?.removeFromSuperview();settingsHeader=nil;settingsTitle=nil
    systemView?.removeFromSuperview();systemView=nil
    socialHeader?.removeFromSuperview();socialHeader=nil
    navigationLabel?.removeFromSuperview();tabScroll?.removeFromSuperview();backButton?.removeFromSuperview();trailingAccessory?.removeFromSuperview()
    navigationLabel=nil;tabScroll=nil;backButton=nil
    if socialNavigation, let page {
      MainActor.assumeIsolated {
        let header = ReadySocialNavigation(tabs:tabs, selected:selected, accessory:trailingAccessory,
          startingFrame:socialIndicatorOrigin,
          onSelect:{ [weak self] id in
            guard let self, self.active?.id == request.id else { return }
            _ = self.selectSocialTab(id)
          })
        socialHeader = header
        page.addSubview(header, positioned:.above, relativeTo:scroll)
      }
      return
    }
    if settingsNavigation, let page {
      MainActor.assumeIsolated { buildSettingsNavigation(in:page) }
      return
    }
    let heading=NSTextField(labelWithString:navigationTitle);heading.font = .systemFont(ofSize:13,weight:.semibold);heading.textColor=ReadyControlStyle.note
    document.addSubview(heading);navigationLabel=heading
    if onBack != nil {
      let back=PageActionButton(title:loc("← Indietro"),target:self,action:#selector(backClicked(_:)))
      back.isBordered=false;back.focusRingType = .none;back.requestID=request.id;back.navigationID=navigationID;document.addSubview(back);backButton=back
    }
    let strip=NSScrollView();strip.drawsBackground=false;strip.hasHorizontalScroller=true;strip.autohidesScrollers=true
    let row=PageDocument();strip.documentView=row;document.addSubview(strip);tabScroll=strip;tabDocument=row
    tabButtons=tabs.enumerated().map{index,tab in
      let button=PageActionButton(title:tab.title,target:self,action:#selector(tabClicked(_:)))
      button.tag=index;button.requestID=request.id;button.navigationID=navigationID;button.role=tab.id==selected ? .primary:.normal
      button.isBordered=false;button.focusRingType = .none;button.setButtonType(.momentaryPushIn);row.addSubview(button);return button
    }
    if let accessory = trailingAccessory {
      row.addSubview(accessory)
    }
  }
  private var settingsListRow: ReadySettingsTabButton? {
    guard !settingsTabButtons.isEmpty else { return nil }
    let index = tabs.firstIndex { $0.id == settingsListFocus } ?? 0
    return settingsTabButtons[index]
  }

  @MainActor private func buildSettingsNavigation(in page:PageSurface) {
    let header = SettingsNavigationSurface()
    header.identifier = NSUserInterfaceItemIdentifier("ready.settings.navigation")
    page.addSubview(header, positioned: .above, relativeTo: scroll)
    settingsHeader = header
    header.setAccessibilityLabel(loc("Impostazioni"))
    if !(hostProvider() is MetalCanvas) {
      let heading = NSTextField(labelWithString:loc("Impostazioni"))
      heading.textColor = .white
      header.addSubview(heading)
      settingsTitle = heading
    }
    let back = ReadySettingsTabButton(title: "←", isBack: true)
    back.setAccessibilityLabel(loc("Indietro"))
    back.onActivate = { [weak self] in _ = self?.exitSettings() }
    header.addSubview(back)
    settingsBackButton = back
    (hostProvider() as? MetalCanvas)?.headerBack = back

    let strip = DetailScrollView(frame: .zero)
    strip.drawsBackground = false
    strip.contentView.drawsBackground = false
    strip.hasVerticalScroller = true
    strip.autohidesScrollers = true
    strip.scrollerStyle = .overlay
    let row = ReadyListDocument()
    strip.documentView = row
    header.addSubview(strip)
    tabScroll = strip
    tabDocument = row
    settingsTabButtons=tabs.map { tab in
      let symbol = SettingsPageSection(rawValue:tab.id)?.symbol
      let button=ReadySettingsTabButton(title:tab.title, categorySymbol:symbol)
      button.identifier = NSUserInterfaceItemIdentifier("ready.settings." + tab.id)
      button.onActivate={ [weak self,weak button] in
        guard let self, let button, self.settingsTabButtons.contains(where:{ $0 === button }) else { return }
        _=self.selectSettingsTab(tab.id)
      }
      button.onFocus={ [weak self,weak button] in
        guard let self, let button else { return }
        if self.showingSettingsList { self.settingsListFocus = tab.id }
        self.revealSettingsTab(button)
      }
      row.addSubview(button)
      return button
    }
    updateSettingsNavigation()
  }

  @MainActor private func updateSettingsNavigation() {
    tabScroll?.identifier = .init(showingSettingsList ? "ready.settings.list" : "ready.settings.sidebar")
    for (button,tab) in zip(settingsTabButtons,tabs) {
      if button.title != tab.title { button.title = tab.title }
      let active = tab.id == selected
      if button.selected != active { button.selected = active }
    }
    if let current = settingsTabButtons.first(where: \.selected),
       let prior = focusedControl() as? ReadySettingsTabButton,
       prior !== current, prior !== settingsBackButton {
      windowProvider()?.makeFirstResponder(current)
    }
    if showingSettingsList, let document {
      let summary = ReadySystemSummary(cached:lastSystemInfo,reader:systemInfoReader)
      systemView = summary
      summary.onUpdate = { [weak self,weak summary] info in
        guard let self, self.systemView === summary, self.showingSettingsList else { return }
        self.lastSystemInfo = info
        self.layoutCurrentNow()
        self.onDisplayProjectionChanged?()
      }
      document.addSubview(summary)
    }
  }

  @MainActor private func layoutSettingsHeader(in viewport: NSRect, geometry: SettingsPageGeometry) {
    guard let settingsHeader, let tabScroll, let tabDocument else { return }
    settingsHeader.frame = viewport
    let heading = SectionHeaderLayout(width:viewport.width,playback:(hostProvider() as? MetalCanvas)?.webApps.playback != nil)
    settingsBackButton?.frame = heading.back
    settingsTitle?.frame = heading.title
    settingsTitle?.attributedStringValue = heading.caption()
    let rowStep = geometry.rowStep
    tabScroll.frame = NSRect(x:geometry.inset,y:geometry.top,width:geometry.sidebarWidth,height:geometry.height)
    let rowWidth = tabScroll.contentSize.width
    for (index, button) in settingsTabButtons.enumerated() {
      button.frame = NSRect(x:0,y:CGFloat(index)*rowStep,width:rowWidth,height:rowStep-3)
    }
    tabDocument.frame = NSRect(x:0,y:0,width:rowWidth,
                                height:max(tabScroll.contentSize.height,CGFloat(settingsTabButtons.count)*rowStep-3))
    let chosen = settingsTabButtons.first(where: \.selected)
    (tabDocument as? ReadyListDocument)?.markSelection(projectionViewport == nil ? chosen : nil)
    if let button = settingsTabButtons.first(where: \.focused) ?? chosen {
      revealSettingsTab(button)
    }
  }

  @MainActor private func animatesDetails(in surface: PageSurface) -> Bool {
    projectionViewport == nil && surface.window?.isVisible == true &&
      (hostProvider() as? MetalCanvas)?.drawsListFocus != false &&
      !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
  }

  @MainActor private func bindSection(_ surface:PageSurface) {
    guard projectionViewport == nil, let canvas = hostProvider() as? MetalCanvas,
          canvas.drawsListFocus, (canvas.animatesSections || surface.tracksSection),
          let scroll else { return }
    surface.tracksSection = true
    // Keep the visual header (including the back button) above the soft
    // contrast gradient without covering the real toolbar's hit targets.
    surface.layer?.zPosition = 102
    scroll.wantsLayer = true
    let content = scroll.layer
    if let socialHeader {
      // The header above stays as it is: the sections belong to the page.
      let sections = socialHeader.layer
      canvas.sectionPresentation.mount(.social,view:surface) { phase in
        let arrival = SettingsTransition.contentOpacity(phase)
        for layer in [sections,content] {
          layer?.opacity = Float(arrival)
          layer?.setAffineTransform(CGAffineTransform(translationX:0,y:-18*(1-arrival)))
        }
      }
    } else if let strip = tabScroll {
      strip.wantsLayer = true
      settingsBackButton?.wantsLayer = true
      for button in settingsTabButtons { button.wantsLayer = true }
      let rows = settingsTabButtons.compactMap(\.layer)
      let back = settingsBackButton?.layer
      let list = strip.layer
      canvas.sectionPresentation.mount(.settings,view:surface) { phase in
        let arrival = SettingsTransition.arrival(phase,index:0)
        let drop = CGAffineTransform(translationX:0,y:-18*(1-arrival))
        list?.setAffineTransform(drop)
        content?.setAffineTransform(drop)
        list?.opacity = Float(arrival)
        for (index,layer) in rows.enumerated() {
          layer.opacity = Float(SettingsTransition.arrival(phase,index:index))
        }
        if let back { SettingsTransition.title(back,opacity:SettingsTransition.titleOpacity(phase)) }
        content?.opacity = Float(SettingsTransition.contentOpacity(phase))
      }
    }
    canvas.redraw()
  }

  @MainActor private func revealSettingsTab(_ button: ReadySettingsTabButton) {
    guard let strip = tabScroll, let list = tabDocument else { return }
    _ = list.scrollToVisible(button.frame)
    strip.reflectScrolledClipView(strip.contentView)
  }

  @MainActor private static func flattenCards(in view: NSView, enabled: Bool) {
    if let card = view as? MetalCard { card.settingsFlat = enabled }
    if let accounts = view as? AccountSettingsView { accounts.settingsFlat = enabled }
    for child in view.subviews { flattenCards(in: child, enabled: enabled) }
  }

  private func configureSurface(_ surface: PageSurface, content: NSView?) {
    surface.wantsLayer = true
    let transparent = settingsNavigation || socialNavigation || content is ReadyPageTransparentContent
    surface.layer?.backgroundColor = transparent ? NSColor.clear.cgColor : NSColor(white:0.1,alpha:1).cgColor
    surface.railHandlesScrolling = (content as? GameSessionPageView)?.embeddedOnHome == true
    if settingsNavigation || content is WebAppPage {
      surface.chromePassthroughHeight = 0
    } else if let game = content as? GameSessionPageView {
      surface.chromePassthroughHeight = MainActor.assumeIsolated { game.homeControlsTop }
    } else {
      surface.chromePassthroughHeight = 84
    }
  }

  var displaySurface: NSView? { active != nil ? page : nil }
  var displayDocument: NSView? { active != nil && !showingSettingsList ? document : nil }
  var displayBackground: NSColor? { page?.layer?.backgroundColor.flatMap(NSColor.init(cgColor:)) }

  var displayContent: (view: NSView?, title: String, message: String, tabs: [ReadyPageTab], selected: String?) {
    (active?.content, active?.title ?? "", active?.message ?? "", tabs, selected)
  }

  func layoutCurrentNow(){
    precondition(Thread.isMainThread);layoutPage()
    active?.content?.layoutSubtreeIfNeeded()
    layoutPage()
  }
  private func scheduleLayout(focus:NSView?=nil){
    if let focus{pendingFocus=focus}
    guard !layoutScheduled,let id=active?.id else{return};layoutScheduled=true
    DispatchQueue.main.async{[weak self]in
      guard let self,self.active?.id==id else{return}
      self.layoutScheduled=false;self.layoutPage()
    }
  }
  private func layoutPage(){
    guard !layingOut,let request=active,let surface=page,let scroll,let document,let messageLabel,let titleLabel else{return}
    layingOut=true;defer{layingOut=false}
    if let host=hostProvider(){surface.frame=pageRect(host.bounds)}
    let bounds = surface.bounds
    configureSurface(surface, content: request.content)
    let geometry = SettingsPageGeometry(bounds, categories:tabs.count)
    if let socialHeader {
      MainActor.assumeIsolated { socialHeader.arrange(in:bounds,projected:projectionViewport != nil) }
      scroll.frame = SocialPageGeometry(bounds).body
      document.reservedTop = 0
      scroll.scrollerInsets = NSEdgeInsets()
      if let content = request.content {
        MainActor.assumeIsolated { Self.flattenCards(in:content, enabled:true) }
      }
    } else if settingsNavigation {
      MainActor.assumeIsolated { layoutSettingsHeader(in: bounds, geometry: geometry) }
      scroll.frame = NSRect(x: geometry.detailX, y: geometry.top, width: geometry.detailWidth, height: geometry.height)
      document.reservedTop = 0
      scroll.scrollerInsets = NSEdgeInsets()
      if showingSettingsList, let systemView {
        titleLabel.isHidden = true
        messageLabel.isHidden = true
        noticeLabel?.isHidden = true
        scroll.wantsLayer = true
        MainActor.assumeIsolated { systemView.arrange(in:scroll.contentSize) }
        document.setFrameSize(systemView.frame.size)
        let clip = scroll.contentView
        clip.scroll(to:clip.constrainBoundsRect(clip.bounds).origin)
        scroll.reflectScrolledClipView(clip)
        return
      }
      if let content = request.content {
        MainActor.assumeIsolated { Self.flattenCards(in: content, enabled: true) }
      }
    } else if let game = request.content as? GameSessionPageView, game.embeddedOnHome {
      let top = MainActor.assumeIsolated { game.placeBelowRail(in: bounds.size,
        factor: projectionViewport == nil ? (hostProvider() as? MetalCanvas)?.interfaceScale ?? 1 : projectionFactor) }
      surface.chromePassthroughHeight = top
      scroll.frame = NSRect(x:0, y:top, width:bounds.width, height:max(0, bounds.height - top))
      document.reservedTop = 0
      scroll.scrollerInsets = NSEdgeInsets()
    } else {
      scroll.frame = bounds
      document.reservedTop = surface.chromePassthroughHeight
      scroll.scrollerInsets = NSEdgeInsets(top: surface.chromePassthroughHeight, left: 0, bottom: 0, right: 0)
    }
    let viewport = NSRect(origin: .zero, size: scroll.contentSize)
    let padding: CGFloat = settingsNavigation ? 4 : (request.content is ReadyPageViewportFillingContent ? 16 : 40)
    let gap: CGFloat = 12, width = max(0, viewport.width - padding * 2)
    if request.content is ReadyPageEdgeToEdgeContent || socialNavigation {
      titleLabel.isHidden=true;messageLabel.isHidden=true;navigationLabel?.isHidden=true;backButton?.isHidden=true;tabScroll?.isHidden = !settingsNavigation
      var bottom:CGFloat=0
      if let content=request.content{
        // A session can change from two columns to one on resize. Measure
        // its scrollable height using the new viewport width on this pass.
        if content.frame.width != viewport.width {
          content.setFrameSize(NSSize(width: viewport.width, height: content.frame.height))
        }
        let height=(content as?ReadyPageViewportFillingContent).map{max(viewport.height,$0.minimumPageHeight)} ?? content.frame.height
        content.setFrameSize(NSSize(width:viewport.width,height:height));content.frame.origin = .zero
        content.layoutSubtreeIfNeeded();bottom=content.frame.maxY
      }
      if let noticeLabel{
        noticeLabel.stringValue=inlineNotice ?? "";noticeLabel.isHidden=inlineNotice==nil
        if socialNavigation {
          noticeLabel.frame = NSRect(x:0,y:bottom+6,width:viewport.width,height:height(of:noticeLabel,width:viewport.width))
        } else {
          noticeLabel.frame=NSRect(x:150,y:104,width:max(0,viewport.width-190),height:height(of:noticeLabel,width:max(1,viewport.width-190)))
        }
        document.addSubview(noticeLabel,positioned:.above,relativeTo:request.content)
        if inlineNotice != nil{bottom=max(bottom,noticeLabel.frame.maxY+gap)}
      }
      if !actionButtons.isEmpty{bottom=layoutActions(width:width,x:padding,y:bottom+24)+padding}
      document.setFrameSize(NSSize(width:viewport.width,height:max(viewport.height,bottom)))
    }else{
      var y: CGFloat = settingsNavigation ? 6 : (!navigationTitle.isEmpty || onBack != nil ? 104 : 84)
      navigationLabel?.isHidden = settingsNavigation || navigationTitle.isEmpty
      backButton?.isHidden = settingsNavigation || onBack == nil
      if !settingsNavigation && (!navigationTitle.isEmpty || onBack != nil){
        let backWidth:CGFloat=onBack==nil ? 0:110
        navigationLabel?.frame=NSRect(x:padding,y:y+7,width:max(0,width-backWidth-12),height:20)
        backButton?.frame=NSRect(x:padding+max(0,width-backWidth),y:y,width:backWidth,height:32);y+=44
      }
      if settingsNavigation {
        tabScroll?.isHidden=false
      } else if !tabs.isEmpty || trailingAccessory != nil {
        tabScroll?.isHidden=false;tabScroll?.frame=NSRect(x:padding,y:y,width:width,height:38)
        var x:CGFloat=0
        for button in tabButtons{let w=max(82,button.intrinsicContentSize.width+12);button.frame=NSRect(x:x,y:0,width:w,height:32);x+=w+8}
        if let accessory = trailingAccessory {
          let accW: CGFloat = accessory.frame.width > 0 ? accessory.frame.width : 150
          let accH: CGFloat = 32
          accessory.frame = NSRect(x: max(x + 12, width - accW), y: 0, width: accW, height: accH)
        }
        tabDocument?.frame=NSRect(x:0,y:0,width:max(width,x-8),height:32);y+=44
      }else{tabScroll?.isHidden=true}
      // The selected category already identifies its controls. Preserve the
      // headings of nested dialogs and recovery/confirmation pages.
      let categoryContent = settingsNavigation && settingsRootID == request.id && selected != nil &&
        request.content != nil
      titleLabel.stringValue = request.title
      titleLabel.isHidden = categoryContent || titleLabel.stringValue.isEmpty
      if !titleLabel.isHidden{let h=height(of:titleLabel,width:width);titleLabel.frame=NSRect(x:padding,y:y,width:width,height:h);y+=h+gap}
      if let noticeLabel{
        noticeLabel.stringValue=inlineNotice ?? "";noticeLabel.isHidden=inlineNotice==nil
        if inlineNotice != nil{let h=height(of:noticeLabel,width:width);noticeLabel.frame=NSRect(x:padding,y:y,width:width,height:h);y+=h+gap}
      }
      messageLabel.isHidden = categoryContent || request.message.isEmpty
      if !messageLabel.isHidden{let h=height(of:messageLabel,width:width);messageLabel.frame=NSRect(x:padding,y:y,width:width,height:h);y+=h+gap}
      var totalWidth=viewport.width
      if let content=request.content{
        let targetHeight: CGFloat
        if let filling = content as? ReadyPageViewportFillingContent {
          targetHeight = max(filling.minimumPageHeight, viewport.height - y - 16)
        } else if content is ReadyDialogContentSizing {
          targetHeight = content.frame.height
        } else {
          targetHeight = content.frame.height
        }
        content.setFrameSize(NSSize(width:width,height:targetHeight))
        content.frame.origin=NSPoint(x:padding,y:y);content.layoutSubtreeIfNeeded();y=content.frame.maxY+16
        totalWidth=max(totalWidth,content.frame.maxX+padding)
      }
      if !actionButtons.isEmpty{y=layoutActions(width:width,x:padding,y:y)}
      document.setFrameSize(NSSize(width:totalWidth,height:max(viewport.height,y+padding)))
    }
    surface.layoutSubtreeIfNeeded()
    let limited=scroll.contentView.constrainBoundsRect(scroll.contentView.bounds);scroll.contentView.scroll(to:limited.origin)
    if let focus=pendingFocus,let content=request.content,focus===content || focus.isDescendant(of:content),!focus.isHiddenOrHasHiddenAncestor{reveal(focus)}
    pendingFocus=nil;scroll.reflectScrolledClipView(scroll.contentView)
  }
  @discardableResult private func layoutActions(width:CGFloat,x:CGFloat,y:CGFloat)->CGFloat{
    let minimum=actionButtons.map{max(84,$0.intrinsicContentSize.width+24)}.max() ?? 84
    let columns=max(1,min(actionButtons.count,Int((width+8)/(minimum+8))))
    for(index,button)in actionButtons.enumerated(){
      let w=max(0,(width-CGFloat(columns-1)*8)/CGFloat(columns))
      button.frame=NSRect(x:x+CGFloat(index%columns)*(w+8),y:y+CGFloat(index/columns)*44,width:w,height:36)
    }
    let rows=Int(ceil(Double(actionButtons.count)/Double(columns)))
    return y+CGFloat(rows)*36+CGFloat(max(0,rows-1))*8
  }
  private func reveal(_ view:NSView){
    guard let document,view===document || view.isDescendant(of:document),!view.isHiddenOrHasHiddenAncestor else{return}
    reveal(view.bounds,from:view)
  }
  private func reveal(_ rect:NSRect,from view:NSView){
    guard let document,let scroll else{return}
    let target=document.convert(rect,from:view).insetBy(dx:-8,dy:-8)
    _=document.scrollToVisible(target);scroll.reflectScrolledClipView(scroll.contentView)
  }
  private func revealFocusedControl(_ view:NSView){
    if let tab=view as?ReadySettingsTabButton {
      if settingsTabButtons.contains(where:{$0===tab}){MainActor.assumeIsolated{revealSettingsTab(tab)}}
      return
    }
    guard view is NSControl || view is MetalToggleSwitch || view is ReadyPageActionControl || view is ReadyPageSliderControl || view is PerformancePickerNumberField else{return}
    if let table=view as?NSTableView{
      if table.selectedRow>=0{reveal(table.rect(ofRow:table.selectedRow),from:table)}
      else{reveal(table.visibleRect,from:table)}
    }else{reveal(view)}
  }
  private func revealChangedFocus(){
    guard let focused=focusedControl()else{lastFocusedView=nil;return}
    guard focused !== lastFocusedView else{return};lastFocusedView=focused
    guard let page,focused===page || focused.isDescendant(of:page)else{return}
    // Focusing a custom whole-page responder after reverse must not reveal
    // its entire tall document and move the just-restored banner.
    revealFocusedControl(focused)
  }
  private func height(of label:NSTextField,width:CGFloat)->CGFloat {
    max(16,label.wrappedHeight(width))
  }
  // Projection is metadata-only. When the client is the renderer, measure
  // controls in its logical points instead of shrinking the Mac's document.
  var projectionFactor: CGFloat = 1
  var projectionViewport: CGSize? {
    didSet {
      guard projectionViewport != oldValue, let page else { return }
      MainActor.assumeIsolated { detailMotion.finish() }
      layoutCurrentNow()
      if projectionViewport == nil, settingsNavigation || socialNavigation {
        MainActor.assumeIsolated { bindSection(page) }
      }
      onDisplayProjectionChanged?()
    }
  }

  private func pageRect(_ bounds: NSRect) -> NSRect {
    if let projectionViewport, settingsNavigation || socialNavigation || active?.content is GameSessionPageView {
      return NSRect(origin:.zero, size:projectionViewport)
    }
    return bounds
  }
  @objc private func actionClicked(_ sender:PageActionButton){
    guard sender.isEnabled,let request=active,sender.requestID==request.id,request.actions.indices.contains(sender.tag)else{return}
    let cancelled=request.actions[sender.tag].role == .cancel
    if cancelled && settingsNavigation && request.id == settingsRootID && onBack != nil {
      _ = backFromSettings()
      return
    }
    changeDepth+=1
    finish(sender.tag,notify:true,cancelled:cancelled,landing:true)
    changeDepth-=1;flushLanding()
  }
  @objc private func tabClicked(_ sender:PageActionButton){
    guard let request=active,sender.requestID==request.id,sender.navigationID==navigationID,tabs.indices.contains(sender.tag),tabs[sender.tag].id != selected else{return}
    if !selectSettingsTab(tabs[sender.tag].id) { navigate(tabs[sender.tag].action) }
  }
  @objc private func backClicked(_ sender:PageActionButton){
    guard let request=active,sender.requestID==request.id,sender.navigationID==navigationID else{return}
    if backFromSettings(){return}
    if let onBack{navigate(onBack)}
  }
  func selectSettingsTab(_ id: String) -> Bool {
    guard settingsNavigation, active != nil, let tab=tabs.first(where: { $0.id == id }) else { return false }
    // The open category leads from a page inside it back to its own controls.
    if selected == id, nestedSettings { return backFromSettings() }
    if selected != id {
      rememberSettingsDetail()
      focusSidebarOnAttach = !showingSettingsList && focusedControl() is ReadySettingsTabButton
      MainActor.assumeIsolated { _ = ReadyInterfaceSounds.play(.movement) }
      navigate(tab.action,changingCategory:true)
    }
    return true
  }

  private func rememberSettingsDetail() {
    guard let selected, active?.id == settingsRootID, let document, let scroll else { return }
    let focused = focusedControl()
    let index = controls(in:document).firstIndex(where:{ $0 === focused })
    settingsPositions[selected] = SettingsPosition(scrollTop:scroll.contentView.bounds.minY,focus:index)
  }

  func moveSettingsTab(_ step: Int) -> Bool {
    guard settingsNavigation, active != nil, !tabs.isEmpty,
      let index=tabs.firstIndex(where: { $0.id == (selected ?? settingsListFocus) }) else { return false }
    let next=ControllerNavigation.wrappedIndex(index,count:tabs.count,delta:step)
    if showingSettingsList, let window = windowProvider() {
      focusSetting(settingsTabButtons[next],from:focusedControl(),in:window)
      return true
    }
    return selectSettingsTab(tabs[next].id)
  }

  @discardableResult func selectSocialTab(_ id: String) -> Bool {
    guard socialNavigation, active != nil, let tab = tabs.first(where:{ $0.id == id }) else { return false }
    if selected != id {
      MainActor.assumeIsolated { _ = ReadyInterfaceSounds.play(.movement) }
      // A section change rebuilds the page. Continue from the visible line
      // when a click or bumper press arrives while it is still travelling.
      socialIndicatorOrigin = MainActor.assumeIsolated { socialHeader?.indicatorFrame }
      defer { socialIndicatorOrigin = nil }
      navigate(tab.action)
    }
    return true
  }

  /// False past either end, where the next destination is in the header.
  func moveSocialTab(_ step: Int) -> Bool {
    guard socialNavigation, let index = tabs.firstIndex(where:{ $0.id == selected }),
          tabs.indices.contains(index + step) else { return false }
    return selectSocialTab(tabs[index + step].id)
  }

  func updateSocialTitles(_ titles: [String:String]) {
    guard let socialHeader, active != nil else { return }
    var changed = false
    for (index, tab) in tabs.enumerated() {
      guard let title = titles[tab.id], title != tab.title else { continue }
      changed = true
      tabs[index] = ReadyPageTab(id:tab.id, title:title, action:tab.action)
      MainActor.assumeIsolated { socialHeader.buttons[index].title = title }
    }
    if changed { layoutPage(); onDisplayProjectionChanged?() }
  }

  @discardableResult private func backFromSocial() -> Bool {
    guard socialNavigation, active != nil else { return false }
    if dismissFocusedMenu() { return true }
    MainActor.assumeIsolated { _ = ReadyInterfaceSounds.play(.back) }
    if let onBack { navigate(onBack) } else { cancelCurrent() }
    return true
  }

  private func socialBodyFocus() -> NSView? {
    if let friends = active?.content as? ReadySocialView {
      return MainActor.assumeIsolated { friends.focusFromHeader() }
    }
    guard let document else { return nil }
    return controls(in:document).first
  }

  func handleSocialKey(_ event:NSEvent) -> Bool {
    guard let header=socialHeader,active != nil,let window=windowProvider(),
          event.modifierFlags.intersection([.command,.control,.option]).isEmpty else { return false }
    if event.keyCode == 53 { return backFromSocial() }
    if event.keyCode == 116 || event.keyCode == 121 {
      if !event.isARepeat { onStepHeader?(event.keyCode == 116 ? -1 : 1) }
      return true
    }
    guard let focus=focusedControl(), !(window.firstResponder is NSTextView),
          focus === header || focus.isDescendant(of:header) || active?.content is ReadySocialView || focus is MetalCanvas else { return false }
    switch event.keyCode {
    case 123: return handleController(.move(.left))
    case 124: return handleController(.move(.right))
    case 125: return handleController(.move(.down))
    case 126: return handleController(.move(.up))
    case 36,49,76: return event.isARepeat || handleController(.activate)
    default: return false
    }
  }

  func leaveSettings() {
    discardSettingsHandoff()
    settingsPositions.removeAll()
    focusSidebarOnAttach = false
  }

  func backFromSettings() -> Bool {
    guard settingsNavigation, let request=active else { return false }
    if dismissFocusedMenu() { return true }
    guard canNavigate?() ?? true,
      (request.content as? ReadyPageCancellationPolicy)?.canCancelPage != false else { return true }
    MainActor.assumeIsolated { _ = ReadyInterfaceSounds.play(.back) }
    if request.id != settingsRootID {
      cancelCurrent()
    } else if let settingsParent {
      navigate(settingsParent,changingCategory:true)
    } else if let onBack {
      navigate(onBack)
    }
    return true
  }

  /// The arrow of the header. Neither an open menu nor a page inside a
  /// category keeps it from returning to the screen beneath Settings.
  @discardableResult func exitSettings() -> Bool {
    guard settingsNavigation, let request=active, let onBack else { return false }
    guard canNavigate?() ?? true,
      (request.content as? ReadyPageCancellationPolicy)?.canCancelPage != false else { return true }
    _ = dismissFocusedMenu()
    MainActor.assumeIsolated { _ = ReadyInterfaceSounds.play(.back) }
    navigate(onBack)
    return true
  }

  /// The gear, pressed inside a category, keeps the header and fades the page.
  func changeSettings(_ action: () -> Void) -> Bool {
    guard settingsNavigation, active != nil else { return false }
    rememberSettingsDetail()
    navigate(action,changingCategory:true)
    return true
  }

  func nestSettings(_ parent: @escaping () -> Void) { settingsParent = parent }

  private var nestedSettings: Bool { active?.id != settingsRootID || settingsParent != nil }

  func handleSettingsKey(_ event: NSEvent) -> Bool {
    guard settingsNavigation, active != nil,
      event.modifierFlags.intersection([.command, .control, .option]).isEmpty else { return false }
    switch event.keyCode {
    case 53: return backFromSettings()
    case 116, 121: return event.isARepeat || moveSettingsTab(event.keyCode == 116 ? -1 : 1)
    case 48: return moveSettingsFocus(event.modifierFlags.contains(.shift) ? -1 : 1)
    case 36,49,76:
      guard let canvas = focusedControl() as? MetalCanvas, canvas.focusedPageTool != nil else { return false }
      return event.isARepeat || handleController(.activate)
    case 123, 124, 125, 126:
      let focus = focusedControl()
      if windowProvider()?.firstResponder is NSTextView ||
         (event.keyCode != 123 && !(focus is ReadySettingsTabButton) && !(focus is MetalCanvas)) { return false }
      let direction: ControllerNavigation.Direction
      switch event.keyCode {
      case 123: direction = .left
      case 124: direction = .right
      case 125: direction = .down
      default: direction = .up
      }
      return handleController(.move(direction))
    default: return false
    }
  }

  var settingsNavigationFocused: Bool {
    guard settingsNavigation, active != nil, let focus = focusedControl() else { return false }
    if let canvas = focus as? MetalCanvas { return canvas.focusedPageTool != nil }
    return focus is ReadySettingsTabButton
  }

  /// Keep the responder on the canvas while navigating its real toolbar.
  /// Settings must never reuse the Home or Browse targets underneath it;
  /// on Social the tabs are part of the same row.
  private func toolbarNavigation(_ direction:ControllerNavigation.Direction, tab:Bool = false) -> Bool {
    guard settingsNavigation || socialHeader != nil, let canvas = hostProvider() as? MetalCanvas,
          let window = windowProvider() else { return false }
    let controls = canvas.pageToolIDs
    guard !controls.isEmpty else { return false }
    let focused = focusedControl()
    let index = canvas.focusedPageTool.flatMap { controls.firstIndex(of:$0) }
    let previous: NSView? = socialHeader == nil ? settingsBackButton : nil
    if index == nil {
      if let socialHeader, focused === canvas {
        // A click on the empty header left the focus there.
        let target = MainActor.assumeIsolated { socialHeader.current as NSView? }
        focusSetting(target ?? socialHeader,from:focused,in:window)
        return true
      }
      if let previous, focused === previous && direction == .right {
        return canvas.focusPageTool(controls[0])
      }
      if tab && direction == .left && focused === settingsTabButtons.first {
        return canvas.focusPageTool(controls[controls.count-1])
      }
      return false
    }
    guard let index else { return false }
    switch direction {
    case .left:
      if index > 0 { return canvas.focusPageTool(controls[index - 1]) }
      if let previous { focusSetting(previous,from:focused,in:window) }
    case .right where index + 1 < controls.count:
      return canvas.focusPageTool(controls[index + 1])
    case .down, .right:
      guard direction == .down || tab else { return true }
      if let socialHeader {
        let target = MainActor.assumeIsolated { socialHeader.current as NSView? }
        focusSetting(target ?? socialHeader,from:focused,in:window)
      } else {
        let category = settingsTabButtons.first { button in MainActor.assumeIsolated { button.selected } }
        if let target = category ?? settingsListRow { focusSetting(target,from:focused,in:window) }
      }
    default: break
    }
    return true
  }

  private func moveSettingsFocus(_ step:Int) -> Bool {
    guard let window=windowProvider(),let document else { return false }
    if let overlay=focusedControl() as?MetalDropdownOverlay {
      return MainActor.assumeIsolated { overlay.handleController(.move(step < 0 ? .up:.down)) }
    }
    if toolbarNavigation(step < 0 ? .left : .right,tab:true) { return true }
    let strip = ([settingsBackButton].compactMap { $0 } + settingsTabButtons).map { $0 as NSView }
    let choices=strip+controls(in:document)
    guard !choices.isEmpty else { return false }
    let focused=focusedControl()
    let index=choices.firstIndex(where:{ $0===focused }) ?? (step > 0 ? -1:0)
    let target=choices[ControllerNavigation.wrappedIndex(index,count:choices.count,delta:step)]
    focusSetting(target, from: focused, in: window)
    return true
  }

  private func focusSetting(_ target: NSView, from previous: NSView?, in window: NSWindow) {
    guard target !== previous, window.makeFirstResponder(target) else { return }
    if target === settingsBackButton { (hostProvider() as? MetalCanvas)?.beginNavigation() }
    lastFocusedView = target
    revealFocusedControl(target)
    if settingsNavigation || socialNavigation { MainActor.assumeIsolated { _ = ReadyInterfaceSounds.play(.movement) } }
  }

  private func dismissFocusedMenu() -> Bool {
    guard let focus=focusedControl() else { return false }
    if let overlay=focus as?MetalDropdownOverlay { return MainActor.assumeIsolated { overlay.handleController(.cancel) } }
    var view: NSView?=focus
    while let candidate=view {
      if let menu=candidate as? ReadyPageMenuCancellation, MainActor.assumeIsolated({ menu.dismissOpenMenu(focused:focus) }) { return true }
      view=candidate.superview
    }
    return false
  }

  private func navigate(_ action:()->Void, changingCategory:Bool=false){
    guard canNavigate?() ?? true else{return}
    if let content=active?.content as?ReadyPageCancellationPolicy,!content.canCancelPage{return}
    changeDepth+=1
    let handoff = changingCategory && settingsNavigation && active?.id == settingsRootID
    if active != nil{finish(cancelIndex,notify:true,cancelled:true,landing:false,changingCategory:handoff)}
    action()
    // A close action can lead elsewhere or fail to present a new request.
    discardSettingsHandoff()
    if active==nil{landingPending=true}
    changeDepth-=1;flushLanding()
  }
  private func controls(in view:NSView)->[NSView]{
    func collect(_ item:NSView)->[NSView]{
      if item.isHiddenOrHasHiddenAncestor{return []}
      if let text=item as?NSTextView,text.isSelectable,!text.isEditable{return[text]}
      if let custom=item as?ReadyPageActionControl,MainActor.assumeIsolated({custom.isEnabled}){return [item]}
      if let slider=item as?ReadyPageSliderControl,MainActor.assumeIsolated({slider.isEnabled}){return [item]}
      if let field=item as?PerformancePickerNumberField,MainActor.assumeIsolated({field.isEnabled}){return [item]}
      if let toggle=item as?MetalToggleSwitch, MainActor.assumeIsolated({ toggle.acceptsFirstResponder }) { return [toggle] }
      if let control=item as?NSControl,control.isEnabled,
        control is NSButton || control is NSTableView || (control as?NSTextField)?.isEditable==true{return[control]}
      return item.subviews.flatMap(collect)
    }
    guard let document else{return collect(view)}
    let content=collect(view)
    return content.sorted{a,b in
      let ra=document.convert(a.bounds,from:a),rb=document.convert(b.bounds,from:b)
      return abs(ra.minY-rb.minY)>0.5 ? ra.minY<rb.minY:ra.minX<rb.minX
    }
  }
  private func focusedControl()->NSView?{
    if let editor=windowProvider()?.firstResponder as?NSTextView,editor.isFieldEditor{return editor.delegate as?NSView}
    return windowProvider()?.firstResponder as?NSView
  }
  @discardableResult func handleController(_ action:ControllerNavigation.Action)->Bool {
    precondition(Thread.isMainThread)
    guard active != nil,let surface=page,let window=windowProvider()else{return false}
    if let overlay=focusedControl() as?MetalDropdownOverlay,MainActor.assumeIsolated({ overlay.handleController(action) }){return true}
    let focus=focusedControl()
    guard let focused=(focus.flatMap { $0===surface || $0.isDescendant(of:surface) ? $0:nil }
      ?? (settingsNavigation || socialHeader != nil ? surface:nil)) else{return false}
    if action == .cancel{if !backFromSettings() && !backFromSocial(){cancelCurrent()};return true}
    if settingsNavigation || socialHeader != nil {
      if case .move(let direction) = action, toolbarNavigation(direction) { return true }
      if action == .activate, let canvas = focus as? MetalCanvas, canvas.focusedPageTool != nil {
        canvas.performPageTool()
        return true
      }
    }
    if let header = socialHeader, let friends = active?.content as? ReadySocialView,
       let target = MainActor.assumeIsolated({ friends.focusTarget(from:focused,action:action,currentTab:header.current) }) {
      focusSetting(target,from:focused,in:window)
      return true
    }
    if let slider=focused as?ReadyPageSliderControl,case .move(let direction)=action,
      direction == .left || direction == .right {
      MainActor.assumeIsolated { slider.adjust(direction == .left ? -1:1) }
      return true
    }
    if let popup=focused as?NSPopUpButton,case .move(let direction)=action,direction == .up || direction == .down {
      if let index=ControllerNavigation.nextEnabledIndex(popup.indexOfSelectedItem,enabled:popup.itemArray.map{$0.isEnabled},delta:direction == .up ? -1:1){
        popup.selectItem(at:index);if let selector=popup.action{_=popup.sendAction(selector,to:popup.target)}
      };return true
    }
    if let text=focused as?NSTextView,!text.isEditable,case .move(let direction)=action,direction == .up || direction == .down {
      if let scroll=text.enclosingScrollView {
        let clip=scroll.contentView,maximum=max(0,text.bounds.height-clip.bounds.height)
        let y=min(maximum,max(0,clip.bounds.minY+(direction == .up ? -36:36)))
        clip.scroll(to:NSPoint(x:clip.bounds.minX,y:y));scroll.reflectScrolledClipView(clip)
      };return true
    }
    if let table=focused as?NSTableView,case .move(let direction)=action,direction == .up || direction == .down {
      let delta=direction == .up ? -1:1
      var row=table.selectedRow<0 ? (delta>0 ? 0:table.numberOfRows-1):table.selectedRow+delta
      while row>=0,row<table.numberOfRows{
        if table.delegate?.tableView?(table,shouldSelectRow:row) != false{
          table.selectRowIndexes(IndexSet(integer:row),byExtendingSelection:false);table.scrollRowToVisible(row);reveal(table.rect(ofRow:row),from:table);break
        }
        row+=delta
      };return true
    }
    if action == .activate {
      if let header = socialHeader, focused === header || focused === MainActor.assumeIsolated({ header.current }),
         let first = socialBodyFocus() {
        focusSetting(first, from:focused, in:window)
        return true
      }
      if let custom=focused as?ReadyPageActionControl { MainActor.assumeIsolated{custom.activate()};return true }
      if focused is NSPopUpButton{return true}
      if let text=focused as?NSTextView,!text.isEditable{return true}
      if let toggle=focused as?MetalToggleSwitch{MainActor.assumeIsolated{toggle.isOn.toggle()};return true}
      if let button=focused as?NSButton{button.performClick(nil);return true}
      if let table=focused as?NSTableView,let selector=table.doubleAction{_=table.sendAction(selector,to:table.target);return true}
      if let field=focused as?NSTextField,let selector=field.action,let target=field.target{_=field.sendAction(selector,to:target);return true}
      if let id=active?.id{activatePrimary(id)}
      return true // Page focus must never activate a canvas item behind it.
    }
    if case .move(let direction)=action {
      let content = document ?? surface
      if let header = socialHeader, focused === header || focused.isDescendant(of:header) {
        let strip = MainActor.assumeIsolated { header.buttons }
        let other = controls(in:header).filter { view in !strip.contains(where: { $0 === view }) }
        let row: [NSView] = strip + other
        if direction == .down, let first = socialBodyFocus() {
          focusSetting(first, from:focused, in:window)
        } else if direction == .up {
          _ = (hostProvider() as? MetalCanvas)?.focusPageTool(HeaderTab.social.id)
        } else if let i = row.firstIndex(where:{ $0 === focused }) ?? strip.firstIndex(where:{ button in MainActor.assumeIsolated { button.chosen } }), direction != .down {
          let next = min(row.count-1,max(0,i + (direction == .left ? -1 : 1)))
          focusSetting(row[next], from:focused, in:window)
        }
        return true
      }
      if let header = socialHeader, direction == .up, controls(in:content).first === focused,
         let current = MainActor.assumeIsolated({ header.current }) {
        focusSetting(current, from:focused, in:window)
        return true
      }
      if settingsNavigation, let header = settingsHeader, focused.isDescendant(of: header) {
        if showingSettingsList, direction == .right || direction == .left, let scroll {
          // The overview is read-only. Page through long volume lists while
          // retaining the category under the controller.
          let clip = scroll.contentView
          let step = max(40,clip.bounds.height-72) * (direction == .right ? 1 : -1)
          let destination = clip.constrainBoundsRect(clip.bounds.offsetBy(dx:0,dy:step))
          clip.scroll(to:destination.origin)
          scroll.reflectScrolledClipView(clip)
          return true
        }
        if direction == .right, let target = controls(in: content).first {
          focusSetting(target, from: focused, in: window)
          return true
        }
        let sidebar = ([settingsBackButton].compactMap { $0 } + settingsTabButtons).map { $0 as NSView }
        if direction == .up || direction == .down, let index = sidebar.firstIndex(where: { $0 === focused }) {
          let next = max(0, min(sidebar.count - 1, index + (direction == .up ? -1 : 1)))
          focusSetting(sidebar[next], from: focused, in: window)
        }
        return true
      }
      if settingsNavigation, direction == .left {
        let current = settingsTabButtons.first { button in MainActor.assumeIsolated { button.selected } }
        if let tab = current ?? settingsBackButton {
          focusSetting(tab, from: focused, in: window)
          return true
        }
      }
      let all = controls(in: settingsNavigation ? content : surface)
      guard !all.isEmpty else {
        if settingsNavigation,let scroll{
          let clip=scroll.contentView,delta:CGFloat=direction == .up || direction == .left ? -56:56
          clip.scroll(to:clip.constrainBoundsRect(clip.bounds.offsetBy(dx:0,dy:delta)).origin)
          scroll.reflectScrolledClipView(clip)
          return true
        }
        return false
      }
      let delta=direction == .up || direction == .left ? -1:1
      let index=all.firstIndex(where:{$0===focused}) ?? (delta > 0 ? -1 : all.count)
      let next = max(0, min(all.count - 1, index + delta))
      if settingsNavigation { focusSetting(all[next], from: focused, in: window) }
      else { window.makeFirstResponder(all[next]); lastFocusedView=all[next]; revealFocusedControl(all[next]) }
      return true
    }
    return false
  }
}
