// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore
import QuartzCore

private final class LaunchActionButton:NSButton {
  var actionBody:(()->Void)?
  var primary=false
  var onKey:((NSEvent)->Bool)?,onFocus:(()->Void)?
  override var acceptsFirstResponder:Bool{isEnabled}
  override func becomeFirstResponder()->Bool{onFocus?();needsDisplay=true;return true}
  override func resignFirstResponder()->Bool{needsDisplay=true;return true}
  override func keyDown(with event:NSEvent){if onKey?(event) != true{super.keyDown(with:event)}}
  private var hovered=false
  convenience init(_ title:String,primary:Bool=false,action:@escaping()->Void){
    self.init(frame:.zero);self.title=title;self.primary=primary;actionBody=action
    target=self;self.action=#selector(invoke);isBordered=false;focusRingType = .none
    setAccessibilityLabel(title)
  }
  @objc private func invoke(){actionBody?()}
  override func updateTrackingAreas(){
    trackingAreas.forEach(removeTrackingArea)
    addTrackingArea(NSTrackingArea(rect:bounds,options:[.mouseEnteredAndExited,.activeInKeyWindow,.inVisibleRect],owner:self,userInfo:nil))
    super.updateTrackingAreas()
  }
  override func mouseEntered(with event:NSEvent){hovered=true;needsDisplay=true}
  override func mouseExited(with event:NSEvent){hovered=false;needsDisplay=true}
  override func resetCursorRects(){super.resetCursorRects();addCursorRect(bounds,cursor:.pointingHand)}
  override func draw(_ dirtyRect:NSRect){
    let fill:CGFloat=isHighlighted ? 0.38:hovered ? 0.3:0.22
    (primary ? NSColor.white:NSColor(white:fill,alpha:0.9)).setFill()
    let border=NSBezierPath(roundedRect:bounds.insetBy(dx:1,dy:1),xRadius:9,yRadius:9);border.fill()
    if window?.firstResponder===self{NSColor.white.withAlphaComponent(0.95).setStroke();border.lineWidth=2;border.stroke()}
    let p=NSMutableParagraphStyle();p.alignment = .center
    let text=NSAttributedString(string:title,attributes:[.font:NSFont.systemFont(ofSize:14,weight:.semibold),.foregroundColor:primary ? NSColor.black:.white,.paragraphStyle:p])
    text.draw(in:NSRect(x:8,y:(bounds.height-text.size().height)/2,width:bounds.width-16,height:text.size().height))
  }
}

/// A continuously animated, ordinary in-window view. It creates no window,
/// modal loop, renderer runtime or game process. Core Animation keeps moving
/// while asynchronous account and launch work completes.
final class GameLaunchSplash:NSView,WineLoadingPresentation {
  let gameID:String
  let profileID:UUID?
  var onCancel:(()->Void)?
  var onRetry:(()->Void)?
  private var artwork:ArtworkCache?
  private let picture=CALayer(),shade=CAGradientLayer(),spinner=CAShapeLayer()
  private let titleLabel=NSTextField(labelWithString:"")
  private let placeholder=NSImageView()
  private let loadingLabel=NSTextField(labelWithString:loc("Caricamento"))
  private let errorLabel=NSTextField(wrappingLabelWithString:"")
  private var cancelButton:LaunchActionButton!
  private var retryButton:LaunchActionButton!
  private var artworkGame:Game?
  private var loadedImageIdentifier:ObjectIdentifier?,usesBanner=false,finished=false,failed=false
  private var loadedImageSize=CGSize.zero
  private var heroLease:GameHeroTransitionLease?,retryRequested=false,focusRetry=false
  private var expanding=false,expanded=false
  private var wineHosted=false,wineWindowsVisible=false
  let backgroundPreparation: Bool
  private let wineBlur=WineArtworkBlur()
  var wineLoadingView:NSView{self}
  private var wineArtworkLayer:CALayer?{
    heroLease?.hero?.layer?.sublayers?.first(where:{$0.name=="ready.detail.hero.picture"}) ?? picture
  }
  func setWineWindowsVisible(_ visible:Bool){
    wineHosted=true;wineWindowsVisible=visible;wineBlur.setWindowsVisible(visible,artwork:wineArtworkLayer)
  }
  func cancelWineLoading(){onCancel?()}
  func endWineHosting(){
    wineHosted=false;wineWindowsVisible=false;wineBlur.finish()
    alphaValue=1;layer?.opacity=1;layer?.zPosition=200
  }
  override func hitTest(_ point:NSPoint)->NSView?{
    let target=super.hitTest(point)
    guard wineHosted else{return target}
    let actions:[NSView]=[cancelButton,retryButton,heroLease?.primary].compactMap{$0}
    return actions.contains(where:{target === $0 || target?.isDescendant(of:$0)==true}) ? target:nil
  }
  override var isFlipped:Bool{true}
  override var acceptsFirstResponder:Bool{true}
  init(game:Game,artwork:ArtworkCache?=nil,heroLease:GameHeroTransitionLease?=nil,profileID:UUID?=nil,
       backgroundPreparation: Bool = false){
    gameID=game.id;self.profileID=profileID;self.backgroundPreparation=backgroundPreparation
    self.heroLease=heroLease?.gameID==game.id ? heroLease:nil
    self.artwork = self.heroLease == nil && !backgroundPreparation
      ? (artwork ?? ArtworkCache(maximumPixelSize:2048)) : nil
    super.init(frame:.zero)
    wantsLayer=true;layer?.backgroundColor=self.heroLease==nil ? NSColor.black.cgColor:NSColor.clear.cgColor;layer?.zPosition=200;layer?.masksToBounds=true
    picture.masksToBounds=true;layer?.addSublayer(picture)
    shade.colors=[NSColor.black.withAlphaComponent(0.15).cgColor,NSColor.black.withAlphaComponent(0.35).cgColor,NSColor.black.withAlphaComponent(0.95).cgColor]
    shade.locations=[0,0.48,1];shade.startPoint=CGPoint(x:0.5,y:0);shade.endPoint=CGPoint(x:0.5,y:1)
    layer?.addSublayer(shade)
    placeholder.image=NSImage(systemSymbolName:"gamecontroller.fill",accessibilityDescription:loc("Gioco"))
    placeholder.imageScaling = .scaleProportionallyUpOrDown
    placeholder.contentTintColor = .white
    addSubview(placeholder)
    for label in [titleLabel,loadingLabel,errorLabel]{label.textColor = .white;label.alignment = .center;label.isSelectable=false;addSubview(label)}
    titleLabel.font = .systemFont(ofSize:42,weight:.bold);titleLabel.lineBreakMode = .byTruncatingTail;titleLabel.alignment = .left
    loadingLabel.font = .systemFont(ofSize:15,weight:.medium)
    errorLabel.font = .systemFont(ofSize:14);errorLabel.maximumNumberOfLines=4;errorLabel.isHidden=true
    spinner.fillColor=NSColor.clear.cgColor;spinner.strokeColor=NSColor.white.cgColor
    spinner.lineWidth=3;spinner.lineCap = .round;spinner.strokeStart=0.08;spinner.strokeEnd=0.78
    layer?.addSublayer(spinner)
    cancelButton=LaunchActionButton(loc("Annulla")){[weak self]in self?.onCancel?()}
    retryButton=LaunchActionButton(loc("Riprova"),primary:true){[weak self]in self?.onRetry?()}
    addSubview(cancelButton);addSubview(retryButton);retryButton.isHidden=true
    cancelButton.onKey={[weak self]event in self?.handleLaunchKey(event) ?? false};retryButton.onKey=cancelButton.onKey
    cancelButton.onFocus={[weak self]in self?.focusRetry=false};retryButton.onFocus={[weak self]in self?.focusRetry=true}
    if self.heroLease != nil{
      picture.isHidden=true;shade.isHidden=true;spinner.isHidden=true;placeholder.isHidden=true;titleLabel.isHidden=true;loadingLabel.isHidden=true
      cancelButton.alphaValue=0
      self.heroLease?.onCancel={[weak self]in self?.onCancel?()}
      self.heroLease?.onActivate={[weak self]in
        guard let self else{return};if self.failed && self.focusRetry{self.heroLease?.primary?.performClick(nil)}else{self.onCancel?()}
      }
      self.heroLease?.onMove={[weak self]step in guard let self else{return};if self.failed{self.focusRetry.toggle();self.window?.makeFirstResponder(self.focusRetry ? self.heroLease?.primary:self.cancelButton)}}
    }
    for view:NSView in [titleLabel,loadingLabel,errorLabel,cancelButton,retryButton]{view.wantsLayer=true}
    update(game:game)
    loadingLabel.wantsLayer=true
    setAccessibilityLabel(loc("Avvio di %1$@", game.title))
  }
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  override func viewDidMoveToWindow(){
    super.viewDidMoveToWindow()
    if let lease=heroLease,!lease.acceptsWindow(window){finish();return}
    if window != nil && !finished{startAnimations()}
    else{stopAnimations()}
  }
  private func startAnimations(){
    guard window != nil,!finished else{return}
    guard heroLease==nil else{return}
    if !failed {
      let rotation=CABasicAnimation(keyPath:"transform.rotation.z")
      rotation.fromValue=0;rotation.toValue=Double.pi*2;rotation.duration=1;rotation.repeatCount = .infinity
      spinner.add(rotation,forKey:"loading.rotation")
      let pulse=CABasicAnimation(keyPath:"opacity")
      pulse.fromValue=0.55;pulse.toValue=1;pulse.duration=1.1;pulse.autoreverses=true;pulse.repeatCount = .infinity
      loadingLabel.layer?.add(pulse,forKey:"loading.pulse")
    }
    picture.removeAnimation(forKey:"artwork.motion")
  }
  private func stopAnimations(){
    picture.removeAllAnimations();spinner.removeAllAnimations();loadingLabel.layer?.removeAllAnimations()
  }
  func update(game:Game){
    guard !finished,game.id==gameID else{return}
    titleLabel.stringValue=game.title
    artworkGame=game
    if heroLease==nil{artwork?.prefetch(game:game);refreshArtwork()}
  }
  private func refreshArtwork(){
    guard !finished,!expanding else{return}
    guard heroLease==nil,let game=artworkGame,let artwork else{return}
    let refresh:()->Void={ [weak self] in self?.refreshArtwork() }
    let banner=artwork.image(for:game,role:.banner,refresh:refresh)
    if banner==nil,artwork.hasCachedImage(gameID:game.id,role:.banner){return}
    guard let image=banner ?? artwork.image(for:game,role:.icon,refresh:refresh) else{return}
    let identifier=ObjectIdentifier(image)
    guard loadedImageIdentifier != identifier else{return}
    loadedImageIdentifier=identifier;loadedImageSize=CGSize(width:image.width,height:image.height)
    usesBanner=banner != nil && !GameArtwork.shouldAspectFit(imageSize:loadedImageSize,role:.banner)
    placeholder.isHidden=true
    CATransaction.begin();CATransaction.setAnimationDuration(0.45)
    picture.contents=image;picture.contentsGravity=usesBanner ? .resize:.resizeAspect
    if wineHosted{wineBlur.setWindowsVisible(wineWindowsVisible,artwork:wineArtworkLayer)}
    CATransaction.commit();needsLayout=true
    startAnimations()
  }
  override func layout(){
    super.layout()
    defer{if wineHosted{wineBlur.layout()}}
    if let lease=heroLease{
      lease.resize(to:bounds)
      let primary=lease.primary.map{convert($0.bounds,from:$0)} ?? CGRect(x:bounds.maxX-240,y:bounds.maxY-112,width:192,height:56)
      cancelButton.frame=CGRect(x:primary.minX,y:min(bounds.height-46,primary.maxY+10),width:primary.width,height:36)
      errorLabel.frame=CGRect(x:32,y:max(20,primary.minY-96),width:max(160,bounds.width-64),height:76)
      return
    }
    CATransaction.begin();CATransaction.setDisableActions(true)
    shade.frame=bounds
    placeholder.frame=NSRect(x:bounds.midX-70,y:max(40,bounds.height*0.23),width:140,height:140)
    if usesBanner{picture.frame=GameArtwork.expandedImageRect(imageSize:loadedImageSize,in:bounds,role:.banner)}else{
      let size=min(360,max(120,min(bounds.width*0.45,bounds.height*0.42)))
      let area=CGRect(x:(bounds.width-size)/2,y:max(30,bounds.height*0.14),width:size,height:size)
      picture.frame=GameArtwork.imageRect(imageSize:loadedImageSize,in:area,role:.icon)
    }
    let inset:CGFloat=bounds.width<720 ? 28:48,primaryWidth:CGFloat=168
    let primary=CGRect(x:bounds.width-inset-primaryWidth,y:max(180,bounds.height-180),width:primaryWidth,height:52)
    let titleWidth=max(180,bounds.width-inset*2-primaryWidth-44)
    titleLabel.frame=NSRect(x:inset,y:primary.minY-5,width:titleWidth,height:62)
    spinner.frame=CGRect(x:primary.minX+10,y:primary.midY-12,width:24,height:24)
    spinner.path=CGPath(ellipseIn:CGRect(x:2,y:2,width:20,height:20),transform:nil)
    loadingLabel.frame=primary.insetBy(dx:0,dy:12).offsetBy(dx:8,dy:0)
    errorLabel.alignment = .left;errorLabel.frame=NSRect(x:inset,y:primary.maxY+12,width:titleWidth,height:72)
    cancelButton.frame=NSRect(x:primary.minX,y:primary.maxY+12,width:primary.width,height:38)
    retryButton.frame=primary
    CATransaction.commit()
  }
  /// Move the already mounted source hero, including its original title,
  /// summary and primary button. The fallback picture never participates.
  func expandFromHero(start:Double?=nil,duration:Double=0.32,onStart:((Double,Double)->Void)?=nil){
    guard !finished,!expanded,let lease=heroLease,window != nil else{return}
    guard lease.mount(in:self)else{finish();return}
    lease.onFrame={[weak self]in self?.needsLayout=true;self?.layoutSubtreeIfNeeded()}
    lease.onTimeline={[weak self]begin,duration in
      onStart?(begin,duration)
      guard let self else{return};self.cancelButton.alphaValue=1
      if let layer=self.cancelButton.layer{let fade=CABasicAnimation(keyPath:"opacity");fade.fromValue=0;fade.toValue=1;fade.duration=duration;fade.fillMode = .backwards;fade.beginTime=layer.convertTime(begin,from:nil);layer.add(fade,forKey:"ready.hero.cancel")}
    }
    expanded=true;expanding=true;lease.expand(to:bounds,duration:duration,start:start);needsLayout=true;layoutSubtreeIfNeeded()

    DispatchQueue.main.asyncAfter(deadline:.now()+lease.lastDuration){[weak self]in guard let self,!self.finished else{return};self.expanding=false}
  }
  @discardableResult func reverseHero(duration:Double=0.32,onStart:((Double,Double)->Void)?=nil,completion:@escaping(Bool)->Void)->Bool{
    guard !finished,let lease=heroLease else{return false}
    onCancel=nil;onRetry=nil;lease.onCancel=nil;lease.onActivate=nil;lease.onMove=nil
    cancelButton.isEnabled=false;retryButton.isEnabled=false
    return lease.reverse(duration:duration,onStart:{[weak self]begin,duration in
      onStart?(begin,duration)
      guard let self else{return}
      for view:NSView in [self.cancelButton,self.errorLabel]{
        let alpha=view.alphaValue;view.alphaValue=0
        if let layer=view.layer{let fade=CABasicAnimation(keyPath:"opacity");fade.fromValue=alpha;fade.toValue=0;fade.duration=duration;fade.beginTime=layer.convertTime(begin,from:nil);fade.fillMode = .backwards;layer.add(fade,forKey:"ready.hero.return")}
      }
    },completion:{[weak self]valid in self?.expanding=false;completion(valid)})
  }
  @discardableResult func beginHeroReturn(onStart:((Double,Double)->Void)?=nil,completion:@escaping(Bool)->Void)->Bool{
    guard !finished,let lease=heroLease,window != nil,lease.mount(in:self)else{return false}
    expanded=true;expanding=true
    lease.onFrame={[weak self]in self?.needsLayout=true;self?.layoutSubtreeIfNeeded()}
    lease.setExpanded(to:bounds)
    return reverseHero(onStart:onStart,completion:completion)
  }
  func afterHeroExpansion(_ completion:@escaping()->Void){
    if let lease=heroLease{lease.whenExpanded(completion)}else{completion()}
  }
  func advanceHeroTransition(at time:Double){heroLease?.advance(at:time)}
  var heroTimelineSnapshot:(start:Double,duration:Double){(heroLease?.timelineBegin ?? 0,heroLease?.lastDuration ?? 0)}
  var canReuseForRetry:Bool{retryRequested && !finished && (heroLease?.canRestartLoading ?? true)}
  func prepareRetry(){guard !finished else{return};retryRequested=true}
  func restartLoading(){
    guard !finished else{return};retryRequested=false;failed=false;focusRetry=false;errorLabel.isHidden=true;cancelButton.title=loc("Annulla");retryButton.isHidden=true
    if let lease=heroLease{lease.restartLoading()}else{spinner.isHidden=false;loadingLabel.isHidden=false;startAnimations()}
    needsLayout=true
  }
  func setCloudSyncStatus(_ provider: CloudSaveProvider?) {
    show(provider.map { loc("Sincronizzazione %1$@…", "\($0.title)") }, label: provider.map { "\($0.title)…" })
  }
  /// What the start of the game waits for, or nil when it goes on (SessionManager.onPreparationStatus).
  func setPreparationStatus(_ text: String?) { show(text, label: text) }
  private func show(_ message: String?, label: String?) {
    loadingLabel.stringValue = label ?? loc("Caricamento")
    if heroLease != nil, !failed {
      errorLabel.stringValue = message ?? ""
      errorLabel.isHidden = message == nil
    }
    if let message { NSAccessibility.post(element: self, notification: .valueChanged, userInfo: [.announcement: message]) }
  }
  @discardableResult func restoreHeroIfPossible()->Bool{heroLease?.restoreIfValid() ?? false}
  var expansionSnapshot:(active:Bool,started:Bool,imageReused:Bool){(expanding || heroLease?.state == .expanding,expanded,false)}
  var heroTransitionSnapshot:(usesRealHero:Bool,hero:ObjectIdentifier?,owner:ObjectIdentifier?,primary:ObjectIdentifier?,fallbackVisible:Bool,state:String){
    (heroLease != nil,heroLease?.hero.map(ObjectIdentifier.init),heroLease?.sourceOwner.map(ObjectIdentifier.init),heroLease?.primary.map(ObjectIdentifier.init),!picture.isHidden && picture.contents != nil,heroLease?.state.rawValue ?? "fallback")
  }
  func showError(_ message:String){
    failed=true;focusRetry=true;spinner.isHidden=true;loadingLabel.isHidden=true
    spinner.removeAllAnimations();loadingLabel.layer?.removeAllAnimations()
    errorLabel.stringValue=String(message.prefix(800));errorLabel.isHidden=false
    retryRequested=false;cancelButton.title=loc("Indietro")
    if let lease=heroLease{retryButton.isHidden=true;lease.fail{[weak self]in self?.onRetry?()};window?.makeFirstResponder(lease.primary)}else{retryButton.isHidden=false;window?.makeFirstResponder(retryButton)}
    needsLayout=true
  }
  func finish(restoringHero:Bool=true){
    guard !finished else{return};finished=true
    endWineHosting()
    artwork?.purge();stopAnimations();heroLease?.finish(restoring:restoringHero);heroLease=nil
    expanding=false;picture.contents=nil;onCancel=nil;onRetry=nil;removeFromSuperview()
  }
  override func mouseDown(with event:NSEvent){} // The whole launch surface owns its input.
  private func handleLaunchKey(_ event:NSEvent)->Bool{
    switch event.keyCode{
    case 53:onCancel?()
    case 48,123,124,125,126:
      if failed{focusRetry.toggle()}
      window?.makeFirstResponder(failed && focusRetry ? (heroLease?.primary ?? retryButton):cancelButton)
    case 36,76,49:if failed && focusRetry{onRetry?()}else{onCancel?()}
    default:return false
    };return true
  }
  @discardableResult func handleController(_ action:ControllerNavigation.Action)->Bool{
    guard !finished else{return false}
    switch action{
    case .cancel:onCancel?()
    case .activate:if failed && focusRetry{onRetry?()}else{onCancel?()}
    case .move,.previousStore,.nextStore:
      if failed{focusRetry.toggle()}
      window?.makeFirstResponder(failed && focusRetry ? (heroLease?.primary ?? retryButton):cancelButton)
    case .profiles:break
    }
    return true
  }
  override func keyDown(with event:NSEvent){if !handleLaunchKey(event){super.keyDown(with:event)}}
}
