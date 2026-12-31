// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

private func detailColor(_ hex:Int)->NSColor{
  let gray=(0.2126*CGFloat((hex>>16)&255)+0.7152*CGFloat((hex>>8)&255)+0.0722*CGFloat(hex&255))/255
  return NSColor(srgbRed:gray,green:gray,blue:gray,alpha:1)
}
private final class GameDetailButton:NSButton {
  var invoke:(()->Void)?
  var primary=false
  var transparentWhenIdle=false
  var symbol:String?
  var onKey:((NSEvent)->Bool)?
  var onFocus:(()->Void)?
  var suppressActions=false
  private var hover=false,launchLoading=false
  var launchFading=false
  var transitionOwnsLayout=false
  private let caption=NSTextField(labelWithString:""),loadingIndicator=NSProgressIndicator()
  private var restingCaption:String?
  /// The last launch ended with this error. The button shows it and tries again.
  var failure:String?{didSet{
    guard failure != oldValue else{return}
    setAccessibilityLabel(failure.map(GameLaunchFailure.label) ?? title);needsLayout=true;needsDisplay=true
  }}
  private var failureText:MarqueeLayer?,failureSign:CALayer?
  private func layoutFailure(){
    let shown=launchLoading ? nil:failure
    if shown==nil{for part in [failureText,failureSign]{part?.removeFromSuperlayer()};failureText=nil;failureSign=nil;return}
    guard let layer,let shown,bounds.width>0 else{return}
    let words=failureText ?? MarqueeLayer(),sign=failureSign ?? CALayer()
    if failureText==nil{
      failureText=words;failureSign=sign;sign.contentsGravity = .resizeAspect;sign.contents=LibraryScene.icon("arrow.clockwise")
      layer.addSublayer(words);layer.addSublayer(sign)
    }
    CATransaction.begin();CATransaction.setDisableActions(true)
    let parts=GameLaunchFailure.layout(bounds.size);sign.frame=parts.sign;words.frame=parts.words
    words.show(shown,size:14,scale:window?.backingScaleFactor ?? 2,still:NSWorkspace.shared.accessibilityDisplayShouldReduceMotion)
    CATransaction.commit()
  }
  private var morph=UUID(),savedTitle:String?,savedEnabled=true,savedInvoke:(()->Void)?
  override var title:String{didSet{if !launchLoading{caption.stringValue=title};needsLayout=true;needsDisplay=true}}
  init(_ title:String,primary:Bool=false,invoke:@escaping()->Void){
    super.init(frame:.zero);self.title=title;self.primary=primary;self.invoke=invoke;target=self;action=#selector(clicked);isBordered=false;focusRingType = .none;setButtonType(.momentaryPushIn)
    wantsLayer=true;caption.font = .systemFont(ofSize:14,weight:.semibold);caption.alignment = .center;caption.lineBreakMode = .byTruncatingTail;caption.setAccessibilityElement(false);caption.wantsLayer=true;caption.stringValue=title;addSubview(caption)
    loadingIndicator.appearance=NSAppearance(named:.aqua);loadingIndicator.style = .spinning;loadingIndicator.controlSize = .small;loadingIndicator.isIndeterminate=true;loadingIndicator.wantsLayer=true;loadingIndicator.alphaValue=0;loadingIndicator.setAccessibilityLabel(loc("Avvio del gioco in corso"));addSubview(loadingIndicator)
  }
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  @objc private func clicked(){if !suppressActions{invoke?()}}
  override var acceptsFirstResponder:Bool{isEnabled && !suppressActions && !isHiddenOrHasHiddenAncestor}
  override func becomeFirstResponder()->Bool{onFocus?();needsDisplay=true;return true}
  override func resignFirstResponder()->Bool{needsDisplay=true;return true}
  override func updateTrackingAreas(){trackingAreas.forEach(removeTrackingArea);addTrackingArea(NSTrackingArea(rect:bounds,options:[.mouseEnteredAndExited,.activeInKeyWindow,.inVisibleRect],owner:self,userInfo:nil));super.updateTrackingAreas()}
  override func mouseEntered(with event:NSEvent){hover=true;needsDisplay=true}
  override func mouseExited(with event:NSEvent){hover=false;needsDisplay=true}
  override func resetCursorRects(){super.resetCursorRects();if isEnabled && !suppressActions{addCursorRect(bounds,cursor:.pointingHand)}}
  override func keyDown(with event:NSEvent){if onKey?(event) != true{super.keyDown(with:event)}}
  override func layout(){
    super.layout();guard !transitionOwnsLayout else{return};layoutFailure();caption.isHidden=symbol != nil || failureText != nil
    caption.textColor=(primary ? detailColor(0x112d22):.white).withAlphaComponent(isEnabled || launchLoading ? 1:0.5)
    let textHeight=ceil(caption.attributedStringValue.size().height)
    let inset:CGFloat=launchLoading ? 34:(image == nil ? 12:42)
    caption.frame=CGRect(x:inset,y:(bounds.height-textHeight)/2,width:max(0,bounds.width-inset-12),height:textHeight)
    loadingIndicator.frame=CGRect(x:12,y:bounds.midY-9,width:18,height:18)
  }
  override func draw(_ dirtyRect:NSRect){
    let enabled=isEnabled || launchLoading || launchFading
    let fill=primary ? (isHighlighted ? 0x75cba2:hover && !launchLoading ? 0xc5ffdd:0x9ce9bd):(isHighlighted ? 0x405651:hover ? 0x35494b:0x263539)
    let focused=window?.firstResponder===self
    let path=NSBezierPath(roundedRect:bounds.insetBy(dx:1,dy:1),xRadius:9,yRadius:9)
    if failure != nil && !launchLoading{
      (hover || isHighlighted ? GameLaunchFailure.picked:GameLaunchFailure.ground).setFill();path.fill()
    }else if !transparentWhenIdle || hover || isHighlighted || focused{
      detailColor(fill).withAlphaComponent(enabled ? 1:0.45).setFill();path.fill()
    }
    if focused && !launchLoading{detailColor(0xd2ffe6).setStroke();path.lineWidth=2;path.stroke()}
    if let symbol,let image=NSImage(systemSymbolName:symbol,accessibilityDescription:nil)?.withSymbolConfiguration(NSImage.SymbolConfiguration(paletteColors:[primary ? NSColor.black:NSColor.white])){
      image.draw(in:CanvasGeometry.aspectFit(image.size,in:bounds.insetBy(dx:14,dy:14)),from:.zero,operation:.sourceOver,fraction:enabled ? 1:0.5,respectFlipped:true,hints:nil)
    }else if let image{
      let icon=image.withSymbolConfiguration(NSImage.SymbolConfiguration(paletteColors:[primary ? NSColor.black:NSColor.white])) ?? image
      icon.draw(in:CanvasGeometry.aspectFit(icon.size,in:CGRect(x:14,y:bounds.midY-11,width:22,height:22)),from:.zero,operation:.sourceOver,fraction:1,respectFlipped:true,hints:nil)
    }
  }
  var transitionLayers:[CALayer]{[layer,caption.layer,loadingIndicator.layer].compactMap{$0}}
  var loadingSnapshot:(active:Bool,title:String,caption:String,indicatorVisible:Bool){(launchLoading,title,caption.stringValue,loadingIndicator.alphaValue>0)}
  func prepareLoading(){
    if savedTitle==nil{savedTitle=title;savedEnabled=isEnabled;savedInvoke=invoke}
    launchLoading=true;suppressActions=true;isEnabled=false;title=loc("Caricamento");setAccessibilityLabel(loc("Caricamento del gioco"))
    loadingIndicator.startAnimation(nil);loadingIndicator.alphaValue=1;needsLayout=true;layoutSubtreeIfNeeded()
    needsDisplay=true
  }
  func beginLoading(duration:Double,begin:Double){
    if !launchLoading{prepareLoading()}
    morph=UUID();let epoch=morph
    if let layer=caption.layer{
      let fade=CAKeyframeAnimation(keyPath:"opacity");fade.values=[1,0,0,1];fade.keyTimes=[0,0.40,0.60,1];fade.duration=duration;fade.fillMode = .backwards;fade.beginTime=layer.convertTime(begin,from:nil);layer.add(fade,forKey:"ready.loading.caption")
    }
    if let layer=loadingIndicator.layer{let fade=CABasicAnimation(keyPath:"opacity");fade.fromValue=0;fade.toValue=1;fade.duration=duration;fade.fillMode = .backwards;fade.beginTime=layer.convertTime(begin,from:nil);layer.add(fade,forKey:"ready.loading.indicator")}
    DispatchQueue.main.asyncAfter(deadline:.now()+max(0,begin+duration*0.5-CACurrentMediaTime())){[weak self]in guard let self,self.morph==epoch,self.launchLoading else{return};self.caption.stringValue=loc("Caricamento");self.needsLayout=true}
    needsDisplay=true
  }
  func prepareResting(){
    let old=caption.stringValue
    endLoading();restingCaption=caption.stringValue;caption.stringValue=old;suppressActions=true
    needsLayout=true;layoutSubtreeIfNeeded()
  }
  func beginResting(duration:Double,begin:Double){
    guard let next=restingCaption else{return};restingCaption=nil;morph=UUID();let epoch=morph
    if caption.stringValue==next{return}
    if let layer=caption.layer{let fade=CAKeyframeAnimation(keyPath:"opacity");fade.values=[1,0,0,1];fade.keyTimes=[0,0.4,0.6,1];fade.duration=duration;fade.beginTime=layer.convertTime(begin,from:nil);fade.fillMode = .backwards;layer.add(fade,forKey:"ready.loading.caption")}
    DispatchQueue.main.asyncAfter(deadline:.now()+max(0,begin+duration*0.5-CACurrentMediaTime())){[weak self]in guard let self,self.morph==epoch else{return};self.caption.stringValue=next;self.needsDisplay=true}
  }
  func launchFailed(retry:@escaping()->Void){
    morph=UUID();launchLoading=false;suppressActions=false;isEnabled=true;title=loc("Riprova");caption.stringValue=title;invoke=retry;setAccessibilityLabel(loc("Riprova l’avvio del gioco"))
    loadingIndicator.stopAnimation(nil);loadingIndicator.alphaValue=0;caption.layer?.removeAnimation(forKey:"ready.loading.caption");loadingIndicator.layer?.removeAllAnimations();needsLayout=true;needsDisplay=true
  }
  func endLoading(){
    morph=UUID();restingCaption=nil;launchLoading=false;suppressActions=false;loadingIndicator.stopAnimation(nil);loadingIndicator.alphaValue=0;caption.layer?.removeAnimation(forKey:"ready.loading.caption");loadingIndicator.layer?.removeAllAnimations()
    if let savedTitle{title=savedTitle;isEnabled=savedEnabled;invoke=savedInvoke;setAccessibilityLabel(savedTitle)}
    savedTitle=nil;savedInvoke=nil;caption.stringValue=title;needsLayout=true;needsDisplay=true
  }
}
private final class GameHeroView:NSView {
  let picture=CALayer(),shade=CAGradientLayer(),background=CAGradientLayer()
  var transitionOwnsLayout=false
  var expandedArtwork=false
  var image:CGImage?{didSet{updateImage()}}
  var fallback=""
  var role:GameArtwork.Role = .banner{didSet{updateImage()}}
  override var isFlipped:Bool{true}
  override init(frame:NSRect){
    super.init(frame:frame);identifier=NSUserInterfaceItemIdentifier("detail.hero");wantsLayer=true;layer?.backgroundColor=detailColor(0x203738).cgColor;layer?.masksToBounds=true;picture.name="ready.detail.hero.picture";shade.name="ready.detail.hero.shade"
    background.name="ready.detail.hero.background";background.zPosition = -3
    background.colors=[NSColor(white:0.10,alpha:1).cgColor,NSColor(white:0.035,alpha:1).cgColor,NSColor.black.cgColor];background.locations=[0,0.5,1];background.startPoint=CGPoint(x:0.5,y:0);background.endPoint=CGPoint(x:0.5,y:1);layer?.addSublayer(background)
    picture.zPosition = -2;shade.zPosition = -1;picture.contentsGravity = .resize;layer?.addSublayer(picture);layer?.addSublayer(shade)
    shade.colors=[NSColor.black.withAlphaComponent(0.04).cgColor,NSColor.black.withAlphaComponent(0.18).cgColor,NSColor.black.withAlphaComponent(0.86).cgColor];shade.locations=[0,0.48,1];shade.startPoint=CGPoint(x:0.5,y:0);shade.endPoint=CGPoint(x:0.5,y:1)
  }
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  private func updateImage(){CATransaction.begin();CATransaction.setDisableActions(true);picture.contents=image;needsLayout=true;layoutSubtreeIfNeeded();CATransaction.commit()}
  override func layout(){
    super.layout();guard !transitionOwnsLayout else{return};CATransaction.begin();CATransaction.setDisableActions(true)
    if background.superlayer !== layer{layer?.addSublayer(background)};if picture.superlayer !== layer{layer?.addSublayer(picture)};if shade.superlayer !== layer{layer?.addSublayer(shade)}
    if let image{
      let size=CGSize(width:image.width,height:image.height)
      picture.frame=expandedArtwork ? GameArtwork.expandedImageRect(imageSize:size,in:bounds,role:role):GameArtwork.imageRect(imageSize:size,in:bounds,role:role)
    }else{picture.frame=bounds}
    background.frame=bounds;shade.frame=bounds;CATransaction.commit()
  }
  var transitionLayers:[CALayer]{[layer,background,picture,shade].compactMap{$0}}
}

private final class GameDetailPanel:NSView {
  var focused=false{didSet{needsDisplay=true}}
  override var isFlipped:Bool{true}
  override func draw(_ dirtyRect:NSRect){
    let path=NSBezierPath(roundedRect:bounds.insetBy(dx:1,dy:1),xRadius:16,yRadius:16)
    NSColor(white:0.16,alpha:0.86).setFill();path.fill()
    NSColor(white:focused ? 0.95:0.34,alpha:focused ? 0.9:0.55).setStroke();path.lineWidth=focused ? 2:1;path.stroke()
  }
}
struct DisplayGameDetailContent: Encodable {
  let title: String
  let summary: String
  let description: String
  let facts: String
  let dlc: String
  let version: String
  let storage: String
  let status: String
  let primaryTitle: String
  let primaryEnabled: Bool
  var primaryFailure: String?
  let progress: Double?
}

@MainActor final class GameDetailView:NSView,ReadyDialogContentSizing {
  nonisolated var maximumViewportHeight:CGFloat{900}
  var onPlay:((GameVariant)->Void)?
  var unavailableLaunches = [String: String]()
  /// Why the last launch of this game ended, until the next one.
  var launchFailure: String?
  /// True when the store has a newer build of VARIANT than the installed one.
  var updatePending: ((GameVariant) -> Bool)?
  var onInstall:((GameVariant)->Void)?
  /// The store offers more than one edition: which one is asked in the same place.
  var onChooseEdition:(([GameVariant])->Void)?
  /// Where the game goes, asked in place of the title (InstallChoice.swift).
  weak var installChoice:InstallChoice?{didSet{installPlaces.choice=installChoice}}
  private let installPlaces=InstallChoiceView()
  private var installStop:InstallChoice.Stop?
  private var choosingPlace:Bool{installStop != nil}
  var onOptions:(()->Void)?
  var onDownloadControl:((String,String)->Void)?
  var onDetach:(()->Void)?
  var onBack:(()->Void)?{didSet{backButton?.isHidden=onBack==nil}}
  var onVariantChanged:((GameVariant)->Void)?
  var onDisplayProjectionChanged: (() -> Void)?
  private let artwork:ArtworkCache
  let profile:UUID
  private var game:Game
  private var runningGameID:String?
  private weak var heroLease:GameHeroTransitionLease?
  func protectDuringGame(runningGameID:String?){self.runningGameID=runningGameID;render()}
  private var jobs=[ReadyDownloadJob]()
  private var selectedID:String?
  private var userSelectedID:String?
  private var transferStatus:String?,transferVariantID:String?,transferFraction:Double?
  private var optionsPopup:GameOptionsPopup?
  private let detailPanel=GameDetailPanel(),detailHeading=NSTextField(labelWithString:loc("Dettagli"))
  private var backButton:GameDetailButton!
  private let hero=GameHeroView(),titleLabel=NSTextField(wrappingLabelWithString:""),summary=NSTextField(wrappingLabelWithString:"")
  private let versionLabel=NSTextField(labelWithString:loc("Versione")),picker=NSPopUpButton(frame:.zero,pullsDown:false)
  private let status=NSTextField(wrappingLabelWithString:""),storageLabel=NSTextField(wrappingLabelWithString:""),progress=NSProgressIndicator()
  private struct StorageInfo{let installed:UInt64?,download:UInt64?,available:UInt64?,required:UInt64?,location:String?}
  private var storage=[String:StorageInfo](),controllerFocus:String?
  private let aboutHeading=NSTextField(labelWithString:loc("Informazioni sul gioco")),about=NSTextField(wrappingLabelWithString:""),facts=NSTextField(wrappingLabelWithString:"")
  private let dlcHeading=NSTextField(labelWithString:loc("Contenuti aggiuntivi inclusi")),dlcList=NSTextField(wrappingLabelWithString:"")
  private var play:GameDetailButton!,options:GameDetailButton!,control:GameDetailButton!
  private var observer:NSObjectProtocol?,hadWindow=false,layoutQueued=false
  private var lastWidth:CGFloat = -1
  private func visibleVariants(in game:Game)->[GameVariant]{Self.visibleVariants(in:game,keeping:userSelectedID)}
  private static func visibleVariants(in game:Game,keeping chosen:String?)->[GameVariant]{
    game.variants.filter{variant in
      if variant.id==game.selectedVariant || variant.id==chosen{return true}
      let placeholder=variant.id==variant.platform.rawValue && !variant.installed && variant.architecture == .unknown
        && variant.executable==nil && variant.workingDirectory==nil && variant.installationRoot==nil && variant.arguments.isEmpty
      guard placeholder else{return true}
      return !game.variants.contains{other in other.id != variant.id && other.platform==variant.platform
        && (other.installed || other.architecture != .unknown || (other.executable.map{!$0.isEmpty} ?? false))}
    }
  }
  private var presentedVariants:[GameVariant]{visibleVariants(in:game)}
  /// What can be installed, one edition for each platform.
  static func installableEditions(of game:Game,selected:String?=nil)->[GameVariant]{
    let variants=visibleVariants(in:game,keeping:selected).filter{!$0.installed}
    var seen=Set<GamePlatform>()
    return variants.map(\.platform).filter{seen.insert($0).inserted}.compactMap{platform in
      let values=variants.filter{$0.platform==platform}
      return values.first{$0.id==selected} ?? values.first{$0.id==game.currentVariant?.id} ?? values.first
    }
  }
  var selectedVariant:GameVariant?{
    let choices=presentedVariants
    return choices.first{$0.id==selectedID} ?? choices.first{$0.id==game.currentVariant?.id} ?? choices.first
  }
  var artworkSnapshot:(role:GameArtwork.Role,hasImage:Bool){(hero.role,hero.image != nil)}
  var displayContent: DisplayGameDetailContent {
    DisplayGameDetailContent(title: titleLabel.stringValue, summary: summary.stringValue,
      description: about.stringValue, facts: facts.stringValue, dlc: dlcList.stringValue,
      version: versionLabel.stringValue, storage: storageLabel.stringValue, status: status.stringValue,
      primaryTitle: play.title, primaryEnabled: play.isEnabled, primaryFailure: play.failure,
      progress: progress.isHidden || progress.isIndeterminate ? nil : progress.doubleValue)
  }
  var displayHero: CGImage? { hero.image }
  var displayHeroAspectFit: Bool {
    guard let image = hero.image else { return true }
    return GameArtwork.shouldAspectFit(imageSize: CGSize(width: image.width, height: image.height), role: hero.role)
  }
  var displayOptions: NSView? { optionsPopup }
  func activateDisplayPrimary() { if play.isEnabled { activatePrimary() } }
  func activateDisplayOptions() { if options.isEnabled { activateOptions() } }
  private func activateOptions(){
    if choosingPlace{ReadyInterfaceSounds.play(.back);installChoice?.close(returning:true)}else{onOptions?()}
  }
  var detailSnapshot:(gameID:String,variantID:String?,primaryTitle:String,primaryEnabled:Bool,contentHeight:CGFloat){(game.id,selectedVariant?.id,play.title,play.isEnabled,frame.height)}
  override var isFlipped:Bool{true}
  override var isOpaque:Bool{false}
  override var acceptsFirstResponder:Bool{true}
  override func draw(_ dirtyRect:NSRect){
    if controllerFocus=="body"{detailColor(0x9ce9bd).setFill();NSRect(x:aboutHeading.frame.minX,y:aboutHeading.frame.maxY+3,width:min(160,bounds.width),height:2).fill()}
  }
  init(game:Game,artwork:ArtworkCache,profile:UUID){
    self.game=game;self.artwork=artwork;self.profile=profile;selectedID=game.currentVariant?.id
    super.init(frame:NSRect(x:0,y:0,width:800,height:600))
    appearance=NSAppearance(named:.darkAqua)
    titleLabel.font = .systemFont(ofSize:28,weight:.bold);titleLabel.textColor = .white
    summary.font = .systemFont(ofSize:15,weight:.medium);summary.textColor=detailColor(0xb5cdca);summary.maximumNumberOfLines=1
    versionLabel.font = .systemFont(ofSize:12,weight:.semibold);versionLabel.textColor=detailColor(0x9db7ad)
    status.font = .systemFont(ofSize:12);status.textColor=detailColor(0xb5cdca)
    storageLabel.font = .systemFont(ofSize:12);storageLabel.textColor=detailColor(0x9fb9af)
    aboutHeading.font = .systemFont(ofSize:20,weight:.semibold);aboutHeading.textColor = .white
    detailHeading.font = .systemFont(ofSize:20,weight:.semibold);detailHeading.textColor = .white
    about.font = .systemFont(ofSize:15);about.textColor=detailColor(0xc9d3d3);about.isSelectable=true
    dlcHeading.font = .systemFont(ofSize:20,weight:.semibold);dlcHeading.textColor = .white
    dlcList.font = .systemFont(ofSize:15);dlcList.textColor=detailColor(0xc9d3d3);dlcList.isSelectable=true
    dlcHeading.isHidden=true;dlcList.isHidden=true
    facts.font = .systemFont(ofSize:12);facts.textColor=detailColor(0x9fb9af);facts.isSelectable=true
    picker.target=self;picker.action=#selector(versionChanged);picker.font = .systemFont(ofSize:13)
    progress.style = .bar;progress.minValue=0;progress.maxValue=1
    play=GameDetailButton(loc("Installa"),primary:true){[weak self]in self?.activatePrimary()}
    options=GameDetailButton(loc("Opzioni")){[weak self]in self?.activateOptions()};options.symbol="gearshape";options.setAccessibilityLabel(loc("Opzioni del gioco"));options.toolTip=loc("Opzioni del gioco")
    backButton=GameDetailButton(loc("Indietro")){[weak self]in self?.onBack?()};backButton.symbol="chevron.left";backButton.transparentWhenIdle=true;backButton.toolTip=loc("Indietro");backButton.setAccessibilityLabel(loc("Indietro"));backButton.setAccessibilityIdentifier("detail.back")
    control=GameDetailButton(loc("Metti in pausa")){[weak self]in self?.controlDownload()}
    for view:NSView in [hero,detailPanel,aboutHeading,about,dlcHeading,dlcList,picker]{addSubview(view)}
    picker.isHidden=true
    for view:NSView in [detailHeading,storageLabel,versionLabel,status,progress,control,facts]{detailPanel.addSubview(view)}
    for view:NSView in [titleLabel,summary,installPlaces,play,options,backButton]{view.wantsLayer=true;hero.addSubview(view)}
    installPlaces.onKey={[weak self]event in self?.handleDetailKey(event) ?? false}
    for (id,button) in [("primary",play),("options",options),("download",control),("back",backButton)]{
      button?.onKey={[weak self]event in self?.handleDetailKey(event) ?? false}
      button?.onFocus={[weak self]in self?.controllerFocus=id;self?.detailPanel.focused=false;self?.needsDisplay=true;self?.installFocusMoved(id)}
    }
    observer=NotificationCenter.default.addObserver(forName:.readyArtworkChanged,object:artwork,queue:.main){[weak self]note in MainActor.assumeIsolated{guard let self,note.userInfo?["gameID"]as?String==self.game.id else{return};self.updateHero()}}
    picker.setAccessibilityIdentifier("detail.version");play.setAccessibilityIdentifier("detail.primary");options.setAccessibilityIdentifier("detail.options");control.setAccessibilityIdentifier("detail.download-control")
    render()
  }
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  deinit{if let observer{NotificationCenter.default.removeObserver(observer)}}
  override func viewDidMoveToWindow(){super.viewDidMoveToWindow();if window != nil{hadWindow=true}else if hadWindow{hadWindow=false;installChoice?.validate();dismissOptionsPopup(restoreFocus:false);onDetach?()}}
  func update(game:Game,jobs:[ReadyDownloadJob]){
    if self.game.id != game.id{dismissOptionsPopup(restoreFocus:false)}
    self.game=game;self.jobs=jobs
    if choosingPlace{installChoice?.validate()}
    if !game.variants.contains(where:{$0.id==userSelectedID}){userSelectedID=nil}
    if !game.variants.contains(where:{$0.id==selectedID}){selectedID=game.currentVariant?.id}
    render()
  }
  func setTransferStatus(_ message:String?,fraction:Double?=nil){
    transferStatus=message.map{String($0.prefix(1000))};transferVariantID=selectedVariant?.id
    transferFraction=fraction.flatMap{$0.isFinite && (0...1).contains($0) ? $0:nil};render()
  }
  func updateStorage(variantID:String?=nil,installedBytes:UInt64?=nil,downloadBytes:UInt64?=nil,availableBytes:UInt64?=nil,location:String?=nil,requiredBytes:UInt64?=nil){
    guard let id=variantID ?? selectedVariant?.id else{return}
    storage[id]=StorageInfo(installed:installedBytes,download:downloadBytes,available:availableBytes,required:requiredBytes,location:location.map{String($0.prefix(1024))});render()
  }
  private var controllerTargets:[(String,NSControl?)]{
    var values=[(String,NSControl?)]()
    if !backButton.isHidden,onBack != nil{values.append(("back",backButton))}
    for(id,button)in [("primary",play),("options",options),("download",control)]{
      if let button,button.isEnabled,!button.isHidden{values.append((id,button))}
    }
    values.append(("body",nil));values.append(("details",nil));return values
  }
  private func controllerSelect(_ id:String){
    controllerFocus=id
    let focus:NSView
    if let control=controllerTargets.first(where:{$0.0==id})?.1{_=window?.makeFirstResponder(control);control.scrollToVisible(control.bounds);control.needsDisplay=true;focus=control}
    else{_=window?.makeFirstResponder(self);let target=id=="details" ? detailHeading:aboutHeading;_=target.scrollToVisible(target.bounds);focus=target}
    NotificationCenter.default.post(name:.readyDialogContentLayoutChanged,object:self,userInfo:["focus":focus])
    detailPanel.focused=id=="details";needsDisplay=true
  }
  private func controllerScroll(_ amount:CGFloat){
    guard let scroll=enclosingScrollView,let document=scroll.documentView else{return}
    let top=max(0,min(max(0,document.bounds.height-scroll.contentView.bounds.height),scroll.contentView.bounds.minY+amount))
    scroll.contentView.scroll(to:NSPoint(x:scroll.contentView.bounds.minX,y:top));scroll.reflectScrolledClipView(scroll.contentView)
  }
  @discardableResult func handleController(_ action:ControllerNavigation.Action)->Bool{
    if let popup=optionsPopup{return popup.handleController(action)}
    if let lease=heroLease,lease.active{
      switch action{case .cancel:lease.cancelRequested();case .activate:lease.activateRequested();case .move(let direction):lease.moveRequested(direction == .left || direction == .up ? -1:1);case .previousStore:lease.moveRequested(-1);case .nextStore:lease.moveRequested(1);default:break};return true
    }
    if choosingPlace,let installChoice{return installChoice.handle(action)}
    switch action{
    case .cancel:guard let onBack else{return false};onBack();return true
    case .profiles:return false
    case .previousStore:controllerScroll(-240);return true
    case .nextStore:controllerScroll(240);return true
    case .move(let direction):
      if controllerFocus=="body",direction == .right{controllerSelect("details");return true}
      if controllerFocus=="details",direction == .left{controllerSelect("body");return true}
      if controllerFocus=="body" || controllerFocus=="details",direction == .down || direction == .up,let scroll=enclosingScrollView{
        let maximum=max(0,bounds.height-scroll.contentView.bounds.height),offset=scroll.contentView.bounds.minY
        if (direction == .down && offset<maximum-1)||(direction == .up && offset>1){controllerScroll(direction == .down ? 110:-110);return true}
      }
      let targets=controllerTargets,step=(direction == .left || direction == .up) ? -1:1
      let current=controllerFocus.flatMap{id in targets.firstIndex{$0.0==id}} ?? (step>0 ? -1:0)
      controllerSelect(targets[ControllerNavigation.wrappedIndex(current,count:targets.count,delta:step)].0);return true
    case .activate:
      let targets=controllerTargets
      if controllerFocus==nil{controllerSelect(targets.first(where:{$0.0=="primary"})?.0 ?? targets[0].0)}
      if controllerFocus=="body" || controllerFocus=="details"{controllerScroll(240)}
      else if let button=targets.first(where:{$0.0==controllerFocus})?.1 as? NSButton,button.isEnabled{button.performClick(nil)}
      return true
    }
  }
  var navigationSnapshot:(focus:String?,targets:[String],heroFrame:CGRect,storageText:String){(controllerFocus,controllerTargets.map{$0.0},hero.frame,storageLabel.stringValue)}
  var catalogFactsSnapshot:String{facts.stringValue}
  func launchOrigin(in host:NSView)->GameLaunchOrigin?{
    guard window != nil,host.window===window else{return nil}
    return GameLaunchOrigin(gameID:game.id,image:hero.image,isBanner:hero.role == .banner,bannerFrame:host.convert(hero.bounds,from:hero),titleFrame:host.convert(titleLabel.bounds,from:titleLabel),primaryFrame:host.convert(play.bounds,from:play),secondaryFrame:host.convert(options.bounds,from:options))
  }
  var heroLayoutSnapshot:(hero:CGRect,title:CGRect,primary:CGRect,secondary:CGRect){(hero.frame,titleLabel.convert(titleLabel.bounds,to:self),play.convert(play.bounds,to:self),options.convert(options.bounds,to:self))}
  private var currentJob:ReadyDownloadJob? {
    guard let variant=selectedVariant else{return nil}
    return jobs.filter{$0.gameID==game.storeID && $0.platform==variant.platform.rawValue && !["completed","cancelled"].contains($0.state)}.max{$0.sequence<$1.sequence}
  }
  @objc private func versionChanged(){
    let old=selectedID;selectedID=picker.selectedItem?.representedObject as?String;userSelectedID=selectedID;render()
    if old != selectedID,let selectedVariant{onVariantChanged?(selectedVariant)}
  }
  private func activatePrimary(){
    if choosingPlace{installChoice?.pickFocused();return}
    guard let variant=selectedVariant else{return}
    if variant.installed,let job=currentJob{
      if ["paused","interrupted","failed","retry_wait"].contains(job.state){onDownloadControl?(job.id,["failed","retry_wait"].contains(job.state) ? "retry":"resume")}
      return
    }
    if variant.installed{onPlay?(variant)}
    else if let job=currentJob,["paused","interrupted","failed","retry_wait"].contains(job.state){onDownloadControl?(job.id,["failed","retry_wait"].contains(job.state) ? "retry":"resume")}
    else if currentJob==nil{chooseInstallPlatform()}
  }
  private func controlDownload(){
    guard let job=currentJob else{return}
    onDownloadControl?(job.id,["paused","interrupted","failed","retry_wait"].contains(job.state) ? (["failed","retry_wait"].contains(job.state) ? "retry":"resume"):"pause")
  }
  private func chooseInstallPlatform(){
    guard runningGameID==nil else{return}
    let choices=Self.installableEditions(of:game,selected:selectedVariant?.id)
    guard !choices.isEmpty else{return}
    if choices.count==1{onInstall?(choices[0])}else{onChooseEdition?(choices)}
  }
  /// The title gives its place to the libraries and takes it back. The two
  /// buttons keep theirs and change what they say.
  func installChoiceChanged(returning:Bool){
    let content=installChoice?.content(on:.page),stop=installStop
    guard content != nil || stop != nil else{return}
    let turned=(content != nil) != (stop != nil)
    installStop=content?.stop
    let animate=window?.isVisible==true && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
    if turned || installChoice?.stillProgress != nil{turnTitle(away:content != nil,animate:animate)}
    if turned,animate{
      for button in [play,options]{let swap=CATransition();swap.type = .fade;swap.duration=0.16;button?.layer?.add(swap,forKey:"swap")}
    }
    render();installPlaces.refresh(animate:true)
    guard heroLease?.active != true else{return}
    if let next=installStop,next != stop{
      if turned{_=installPlaces.scrollToVisible(installPlaces.bounds)}
      let view:NSView=next == .places ? installPlaces:next == .here ? play:options
      controllerFocus=next == .places ? nil:next == .here ? "primary":"options"
      if window?.firstResponder !== view{_=window?.makeFirstResponder(view)}
    }else if content==nil,returning{controllerSelect("primary")}
    else if content==nil,window?.firstResponder===installPlaces{_=window?.makeFirstResponder(self)}
  }
  private func installFocusMoved(_ id:String){
    guard choosingPlace,let next:InstallChoice.Stop=id=="primary" ? .here:id=="options" ? .back:nil,next != installStop else{return}
    installStop=next;installChoice?.stand(at:next)
  }
  private func turnTitle(away:Bool,animate:Bool){
    let still=away ? installChoice?.stillProgress:nil
    for label in [titleLabel,summary]{
      let from=label.layer?.presentation()?.opacity ?? Float(label.alphaValue)
      label.alphaValue=still.map{1-InstallChoiceGeometry.phase($0,delay:0)} ?? (away ? 0:1)
      label.setAccessibilityHidden(away)
      guard animate,still==nil,let layer=label.layer else{continue}
      let fade=CABasicAnimation(keyPath:"opacity"),rise=CABasicAnimation(keyPath:"transform.translation.y")
      let up:CGFloat=layer.superlayer?.contentsAreFlipped()==true ? -14:14
      fade.fromValue=from;fade.toValue=away ? 0:1;rise.fromValue=CGFloat(1-from)*up;rise.toValue=away ? up:0
      let both=CAAnimationGroup();both.animations=[fade,rise];both.duration=InstallChoiceGeometry.reach
      both.beginTime=layer.convertTime(CACurrentMediaTime(),from:nil)+InstallChoiceGeometry.wait(0,visible:away)
      both.fillMode = .backwards;both.timingFunction=CAMediaTimingFunction(name:away ? .easeOut:.easeIn);layer.add(both,forKey:"choice")
    }
  }
  @discardableResult func presentOptionsPopup(
    game:Game,running:Bool,profileID:UUID?=nil,
    savedExternalGPUSelection:ExternalGPUExecutionSelection?=nil,
    externalGPUSelectionLoadFailed:Bool=false,
    admittedExternalGPURequests:[ExternalGPUExecutionRequest]=[],
    engineGPUOptions:[EngineGPUOption]?=nil,savedEngineGPU:EngineGPUChoice = .automatic,
    nativeGPUDevices: [ExternalGPUDeviceInfo] = [], savedNativeGPU: NativeGPUChoice = .automatic,
    controllerLibrary:ControllerLibrary?=nil,engineHasControllers:Bool=true
  )->GameOptionsPopup?{
    guard heroLease?.active != true,window != nil else{return nil}
    var host=window?.contentView,ancestor:NSView?=self
    while let view=ancestor{if view is MetalCanvas{host=view;break};ancestor=view.superview}
    guard let host else{return nil}
    if choosingPlace{installChoice?.close()}
    dismissOptionsPopup(restoreFocus:false)
    var displayed=game;displayed.title=LibraryEntryPresentation.title(game);displayed.variants=visibleVariants(in:game)
    let popup=GameOptionsPopup(
      game:displayed,selectedVariantID:selectedVariant?.id,running:running,profileID:profileID,
      savedExternalGPUSelection:savedExternalGPUSelection,
      externalGPUSelectionLoadFailed:externalGPUSelectionLoadFailed,
      admittedExternalGPURequests:admittedExternalGPURequests,
      engineGPUOptions:engineGPUOptions,savedEngineGPU:savedEngineGPU,
      nativeGPUDevices: nativeGPUDevices, savedNativeGPU: savedNativeGPU, controllerLibrary:controllerLibrary,
      engineHasControllers:engineHasControllers)
    optionsPopup=popup;popup.frame=host.bounds;popup.autoresizingMask=[.width,.height]
    popup.onCancel={[weak self,weak popup]in
      guard let self,let popup,self.ownsOptionsPopup(popup)else{return}
      self.dismissOptionsPopup()
    }
    host.addSubview(popup,positioned:.above,relativeTo:nil);popup.layoutSubtreeIfNeeded();popup.focusInitial()
    onDisplayProjectionChanged?()
    return popup
  }
  func ownsOptionsPopup(_ popup:GameOptionsPopup)->Bool{optionsPopup===popup && popup.window===window}
  @discardableResult func dismissOptionsPopup(restoreFocus:Bool=true)->Bool{
    guard let popup=optionsPopup else{return false};optionsPopup=nil;popup.finish();window?.recalculateKeyViewLoop()
    if restoreFocus,window != nil,heroLease?.active != true{controllerSelect("options")}
    onDisplayProjectionChanged?()
    return true
  }
  func selectOptionsVariant(_ id:String){
    guard game.variants.contains(where:{$0.id==id})else{return}
    selectedID=id;userSelectedID=id;render();if let selectedVariant{onVariantChanged?(selectedVariant)}
  }
  private func handleDetailKey(_ event:NSEvent)->Bool{
    if let popup=optionsPopup{return popup.handleKey(event)}
    if let lease=heroLease,lease.active{
      switch event.keyCode{case 53:lease.cancelRequested();case 36,76,49:lease.activateRequested();case 48,123,124,125,126:lease.moveRequested(event.modifierFlags.contains(.shift) || event.keyCode==123 || event.keyCode==126 ? -1:1);default:break};return true
    }
    if choosingPlace,installChoice?.handleKey(event)==true{return true}
    switch event.keyCode{
    case 48:
      let targets=controllerTargets,step=event.modifierFlags.contains(.shift) ? -1:1
      let current=controllerFocus.flatMap{id in targets.firstIndex{$0.0==id}} ?? (step>0 ? -1:0)
      controllerSelect(targets[ControllerNavigation.wrappedIndex(current,count:targets.count,delta:step)].0);return true
    case 123:return handleController(.move(.left));case 124:return handleController(.move(.right));case 125:return handleController(.move(.down));case 126:return handleController(.move(.up))
    case 36,76,49:return handleController(.activate);case 53:return handleController(.cancel)
    default:return false
    }
  }
  override func keyDown(with event:NSEvent){if !handleDetailKey(event){super.keyDown(with:event)}}
  var redesignSnapshot:(summaryInHero:Bool,summaryFrame:CGRect,optionsIcon:String?,detailsFrame:CGRect,descriptionFrame:CGRect,choosingPlace:Bool){(summary.superview===hero,summary.convert(summary.bounds,to:self),options.symbol,detailPanel.frame,about.frame,choosingPlace)}
  private func value(_ key:String)->String?{(game.metadata?[key]?.foundation as?String).flatMap{$0.isEmpty ? nil:$0}}
  private func values(_ key:String)->String?{(game.metadata?[key]?.foundation as?[String]).flatMap{$0.isEmpty ? nil:$0.joined(separator:", ")}}
  private static func plain(_ text:String)->String {
    var result=String(text.prefix(24000)).replacingOccurrences(of:"(?i)<(?:br\\s*/?|/p|/div)>",with:"\n",options:.regularExpression)
    result=result.replacingOccurrences(of:"<[^>]*>",with:"",options:.regularExpression)
    for (a,b) in [("&amp;","&"),("&quot;","\""),("&#39;","’"),("&lt;","<"),("&gt;",">"),("&nbsp;"," ")]{result=result.replacingOccurrences(of:a,with:b)}
    return result.trimmingCharacters(in:.whitespacesAndNewlines)
  }
  private func updateHero(){
    guard heroLease?.active != true else{return}
    let refresh:()->Void={ [weak self] in
      MainActor.assumeIsolated {
        self?.updateHero()
        self?.onDisplayProjectionChanged?()
      }
    }
    if let image=artwork.image(for:game,role:.banner,refresh:refresh){hero.role = .banner;hero.image=image}
    else if !artwork.hasCachedImage(gameID:game.id,role:.banner){hero.role = .icon;hero.image=artwork.image(for:game,role:.icon,refresh:refresh)}
  }
  private func render(){
    guard heroLease?.active != true else{return}
    titleLabel.stringValue=LibraryEntryPresentation.title(game);hero.fallback=LibraryEntryPresentation.title(game);updateHero()
    let storeDesc = GameDeduplication.platformsDescription(for: game)
    summary.stringValue = storeDesc + " · " + MetalCanvas.platformLabels(game).joined(separator: " / ")
    about.stringValue=[value("description"),value("shortDescription")].compactMap{$0}.map(Self.plain).first(where:{!$0.isEmpty}) ?? LibraryEntryPresentation.unavailableDescription(game)
    var details=[String]()
    if let text=values("developers"){details.append(loc("SVILUPPATORE   ")+text)}
    if let text=values("publishers"){details.append(loc("EDITORE   ")+text)}
    if let text=values("genres"){details.append(loc("GENERI   ")+text)}
    if let text=values("categories"){details.append(loc("CARATTERISTICHE   ")+text)}
    if let count=GameStorageInfo.bytes(game.metadata?["achievementsCount"]){
      let label = game.store == .epic ? loc("OBIETTIVI EPIC   ") : loc("OBIETTIVI STEAM   ")
      details.append(label+String(count))
    }
    if case .array(let launches)=game.metadata?["launch"]{
      let names=launches.prefix(32).compactMap{item->String? in guard case .object(let launch)=item,case .string(let name)=launch["description"],!name.isEmpty else{return nil};return Self.plain(String(name.prefix(256)))}
      if !names.isEmpty{details.append(loc("AVVIO   ")+Array(Set(names)).sorted().joined(separator:", "))}
    }
    if let text=value("releaseDate"){details.append(loc("USCITA   ")+text)}
    details.insert(loc("PIATTAFORME   ")+storeDesc+" · "+MetalCanvas.platformLabels(game).joined(separator:" / "),at:0)
    let languages=value("supportedLanguages") ?? values("languages") ?? value("languages") ?? value("supported_languages")
    details.append(loc("LINGUE   ")+(languages.map(Self.plain) ?? loc("Non comunicate dallo store")))

    let dlcs: [String]
    if case .array(let list) = game.metadata?["dlcTitles"] {
      dlcs = list.compactMap { item -> String? in
        if case .string(let s) = item { return s }
        return nil
      }
    } else if case .array(let list) = game.metadata?["dlcs"] {
      dlcs = list.compactMap { item -> String? in
        if case .object(let obj) = item, case .string(let title) = obj["title"] { return title }
        if case .string(let s) = item { return s }
        return nil
      }
    } else {
      dlcs = []
    }

    if !dlcs.isEmpty {
      dlcHeading.isHidden = false
      dlcList.isHidden = false
      dlcHeading.stringValue = loc("Contenuti aggiuntivi inclusi (%1$@)", "\(dlcs.count)")
      dlcList.stringValue = dlcs.map { "• " + $0 }.joined(separator: "\n")
      details.append(loc("CONTENUTI EXTRA / DLC   %1$@ inclusi", "\(dlcs.count)"))
    } else {
      dlcHeading.isHidden = true
      dlcList.isHidden = true
      dlcList.stringValue = ""
    }

    details.append(loc("LIBRERIA   ")+storeDesc);facts.stringValue=details.joined(separator:"\n\n")
    let choices=presentedVariants
    if !choices.contains(where:{$0.id==selectedID}){selectedID=selectedVariant?.id}
    picker.removeAllItems()
    let multiStore = GameDeduplication.stores(for: game).count > 1
    for variant in choices{
      let osName = variant.platform == .windows ? "Windows":(variant.installed && (variant.architecture == .arm64 || variant.architecture == .universal) ? "macOS · Apple Silicon":variant.architecture == .x86_64 ? "macOS · Intel":(variant.architecture == .arm64 || variant.architecture == .universal) ? "macOS · ARM64":"macOS")
      let storeName: String
      if variant.id.hasPrefix("epic:") {
        storeName = "Epic Games"
      } else if variant.id.hasPrefix("steam:") {
        storeName = "Steam"
      } else {
        storeName = game.store.title
      }
      let label = multiStore
        ? "\(osName) · \(storeName)" + (variant.installed ? loc(" · Installato") : loc(" · Da installare"))
        : osName + (variant.installed ? loc(" · Installato") : loc(" · Da installare"))
      picker.addItem(withTitle:label);picker.lastItem?.representedObject=variant.id
      if variant.id==selectedID{picker.select(picker.lastItem)}
    }
    picker.isEnabled=choices.count>1
    versionLabel.stringValue=loc("VERSIONE   ")+(selectedVariant?.platform == .macOS ? "macOS":"Windows")
    backButton.isHidden=onBack==nil
    let variant=selectedVariant,job=currentJob,installed=variant?.installed==true
    if installed || job != nil{transferStatus=nil}
    let external=transferVariantID==variant?.id ? transferStatus:nil
    play.title=installed ? loc("Gioca"):job==nil ? loc("Installa subito"):["paused","interrupted"].contains(job!.state) ? loc("Riprendi"):["failed","retry_wait"].contains(job!.state) ? loc("Riprova"):loc("Download in corso")
    play.isEnabled=variant != nil && (installed || job==nil || ["paused","interrupted","failed","retry_wait"].contains(job!.state))
    if installed, job==nil, let variant, updatePending?(variant)==true { play.title=loc("Aggiorna") }
    // An installed game with a download in the queue is being updated: it shows the download
    // and does not start until it is done.
    if installed, let job {
      play.title=["paused","interrupted"].contains(job.state) ? loc("Riprendi"):["failed","retry_wait"].contains(job.state) ? loc("Riprova"):loc("Aggiornamento in corso")
      play.isEnabled=["paused","interrupted","failed","retry_wait"].contains(job.state)
    }
    if external != nil{play.title=loc("Download in corso");play.isEnabled=false}
    let unavailable = installed ? variant?.executable.flatMap { unavailableLaunches[$0] } : nil
    if unavailable != nil { play.title = loc("Non disponibile"); play.isEnabled = false }
    options.isEnabled=variant != nil;options.title=loc("Opzioni")
    if let runningGameID {
      picker.isEnabled=false
      play.title=game.id==runningGameID ? loc("Riprendi gioco"):loc("Altro gioco in esecuzione")
      play.isEnabled=game.id==runningGameID
      options.title=loc("Opzioni")
      options.isEnabled=game.id==runningGameID
    }
    play.failure=play.isEnabled && play.title==loc("Gioca") ? launchFailure:nil
    let place=installChoice?.content(on:.page)
    if let place{play.title=place.primary;play.isEnabled=place.enabled;play.failure=nil;options.title=loc("Indietro");options.isEnabled=true}
    options.symbol=place==nil ? "gearshape":"arrow.left"
    options.setAccessibilityLabel(options.title);options.toolTip=options.title
    progress.isHidden=job==nil && external==nil;control.isHidden=job==nil
    if let job{
      let names=["queued":loc("In coda"),"preparing":loc("Preparazione"),"running":loc("Download in corso"),"downloading":loc("Download in corso"),"verifying":loc("Verifica dei file"),"paused":loc("In pausa"),"interrupted":loc("Interrotto"),"failed":loc("Download non riuscito"),"retry_wait":loc("Attesa della rete"),"authorization_required":loc("Accedi a Steam per continuare")]
      var description=names[job.state] ?? loc("Download")
      if let fraction=job.fraction{description += " · "+String(format:"%.0f%%",fraction*100)}
      if let completed=job.completed{description += " · "+ByteCountFormatter.string(fromByteCount:completed,countStyle:.file);if let total=job.total{description += " / "+ByteCountFormatter.string(fromByteCount:total,countStyle:.file)}}
      status.stringValue=description;progress.isIndeterminate=job.fraction==nil
      if let fraction=job.fraction{progress.doubleValue=fraction}else{progress.startAnimation(nil)}
      control.title=["paused","interrupted"].contains(job.state) ? loc("Riprendi"):["failed","retry_wait"].contains(job.state) ? loc("Riprova"):loc("Metti in pausa")
    }else if let external{
      status.stringValue=external;progress.isIndeterminate=transferFraction==nil
      if let transferFraction{progress.stopAnimation(nil);progress.doubleValue=transferFraction}else{progress.startAnimation(nil)}
    }else{progress.stopAnimation(nil);status.stringValue=variant.map{$0.installed ? loc($0.verification):loc("Scegli la versione da scaricare. L’architettura macOS verrà verificata sui file installati.")} ?? loc("Nessuna versione disponibile per questo titolo.")}
    if let unavailable, runningGameID == nil { status.stringValue = unavailable }
    // In full where there is room, for whoever does not wait for the button's words.
    if let failure=play.failure{status.stringValue=failure}
    var storageParts=[String]()
    if let variant=selectedVariant{
      let cached=GameStorageDisplayCache.info(metadata:game.metadata ?? [:],platform:variant.platform)
      let info=storage[variant.id] ?? StorageInfo(installed:cached.installedBytes,download:cached.downloadBytes,available:nil,required:cached.requiredBytes,location:variant.installationRoot)
      func bytes(_ value:UInt64)->String{ByteCountFormatter.string(fromByteCount:Int64(min(value,UInt64(Int64.max))),countStyle:.file)}
      if let value=info.installed{storageParts.append((selectedVariant?.installed==true ? loc("Installazione · "):loc("Dimensione installazione · "))+bytes(value))}
      if let value=info.download{storageParts.append(loc("Download · ")+bytes(value))}
      if info.installed==nil,let value=info.required{storageParts.append(loc("Requisito minimo store · ")+bytes(value))}
      if let value=info.available{storageParts.append(loc("Disponibili · ")+bytes(value))}
      if let value=info.location,!value.isEmpty{storageParts.append(value)}
    }
    if let antiCheat = variant?.antiCheat {
      if let variant, ReadyLinuxWineProfile.isPackaged, ReadyLinuxWineProfile.applies(to: game, variant: variant) {
        let backend = ReadyWineBackendChoice.load(profile, game, variant)?.title ?? loc("Scegli Wine in Opzioni › Grafica")
        storageParts.append(loc("EAC rilevato · ") + backend)
      }
      else if antiCheat.providers.contains(.easyAntiCheat) { storageParts.append(loc("File EAC rilevati")) }
      if antiCheat.providers.contains(.battlEye) { storageParts.append(loc("File BattlEye rilevati")) }
      if !antiCheat.scanComplete { storageParts.append(loc("Scansione anti-cheat incompleta")) }
    }
    if storageParts.isEmpty,selectedVariant != nil{storageParts.append(loc("Dimensione non disponibile per questa versione"))}
    storageLabel.stringValue=storageParts.joined(separator:"   ·   ");storageLabel.isHidden=storageParts.isEmpty
    if let controllerFocus,!controllerTargets.contains(where:{$0.0==controllerFocus}){self.controllerFocus=nil}
    scheduleLayout()
    onDisplayProjectionChanged?()
  }
  override func layout(){super.layout();if abs(lastWidth-bounds.width)>0.5{performLayout()}}
  private func scheduleLayout(){
    guard !layoutQueued else{return};layoutQueued=true
    DispatchQueue.main.async{[weak self]in guard let self else{return};self.layoutQueued=false;self.performLayout()}
  }
  private func labelHeight(_ label:NSTextField,_ width:CGFloat)->CGFloat{label.wrappedHeight(width)}
  private func layoutHero(size:CGSize,launching:Bool,titleWidthHint:CGFloat?=nil,summaryWidthHint:CGFloat?=nil){
    hero.expandedArtwork=launching;hero.needsLayout=true
    let fullWidth=max(280,size.width),heroHeight=size.height,padding:CGFloat=32,width=max(216,fullWidth-padding*2),narrow=fullWidth<840
    if !launching{titleLabel.font = .systemFont(ofSize:fullWidth<720 ? 29:40,weight:.bold)}
    let available=narrow ? width:max(240,width-260),titleWidth=min(available,titleWidthHint ?? available),summaryWidth=min(available,summaryWidthHint ?? titleWidth)
    let titleHeight=min(108,max(48,labelHeight(titleLabel,titleWidth)))
    let summaryHeight = summary.stringValue.isEmpty ? 0 : min(32, max(20, labelHeight(summary, summaryWidth)))
    let lowerInset: CGFloat = narrow ? 124 : 36
    summary.frame = CGRect(x: padding, y: heroHeight - lowerInset - summaryHeight, width: summaryWidth, height: summaryHeight)
    titleLabel.frame = CGRect(x: padding, y: summary.frame.minY - titleHeight - 8, width: titleWidth, height: titleHeight)
    let playWidth=min(launching ? 192:176,width-64),buttonsY=heroHeight-(launching ? 112:88)
    play.frame=CGRect(x:fullWidth-padding-playWidth,y:buttonsY,width:playWidth,height:launching ? 56:52)
    options.frame=CGRect(x:play.frame.minX-64,y:buttonsY,width:52,height:52)
    backButton.frame=CGRect(x:24,y:launching ? 20:104,width:44,height:44)
    installPlaces.frame=CGRect(x:0,y:0,width:fullWidth,height:heroHeight)
    if !launching{installPlaces.geometry=InstallChoiceGeometry(page:CGSize(width:fullWidth,height:heroHeight),buttons:play.frame.union(options.frame))}
    for child in [play,options,backButton]{child?.layoutSubtreeIfNeeded()}
  }
  func beginHeroLaunch(in host:NSView,isCurrent:@escaping()->Bool={true})->GameHeroTransitionLease?{
    guard heroLease?.active != true,window != nil,host.window===window,!hero.isHiddenOrHasHiddenAncestor,hero.visibleRect.width>0,hero.visibleRect.height>0 else{return nil}
    layoutSubtreeIfNeeded();let id=game.id,backEnabled=backButton.isEnabled,optionsEnabled=options.isEnabled,titleWidth=titleLabel.frame.width,summaryWidth=summary.frame.width
    let lease=GameHeroTransitionLease(gameID:id,hero:hero,owner:self,primary:play,fadeViews:[options,backButton],isCurrent:{[weak self]in guard let self else{return false};return self.game.id==id && isCurrent()},layers:{[weak self]in
      guard let self else{return []};return self.hero.transitionLayers+[self.titleLabel.layer,self.summary.layer,self.options.layer,self.backButton.layer].compactMap{$0}+self.play.transitionLayers
    },layout:{[weak self]size in self?.layoutHero(size:size,launching:true,titleWidthHint:titleWidth,summaryWidthHint:summaryWidth)},prepareLoading:{[weak self]in
      guard let self else{return};for button in [self.options,self.backButton]{button?.launchFading=true;button?.suppressActions=true;button?.isEnabled=false};self.play.prepareLoading()
    },geometryOwnership:{[weak self]owned in
      guard let self else{return};self.hero.transitionOwnsLayout=owned;for button in [self.play,self.options,self.backButton]{button?.transitionOwnsLayout=owned}
    },loading:{[weak self]duration,begin in
      self?.play.beginLoading(duration:duration,begin:begin)
    },resting:{[weak self]in
      guard let self else{return .zero}
      self.play.prepareResting()
      for button in [self.options,self.backButton]{button?.launchFading=false;button?.suppressActions=true}
      self.backButton.isEnabled=backEnabled;self.options.isEnabled=optionsEnabled
      let fullWidth=max(280,self.bounds.width),narrow=fullWidth<840
      let frame=CGRect(x:0,y:0,width:fullWidth,height:min(620,max(narrow ? 440:390,fullWidth*0.40)))
      self.hero.frame=frame;self.layoutHero(size:frame.size,launching:false);return frame
    },restingStarted:{[weak self]duration,begin in self?.play.beginResting(duration:duration,begin:begin)
    },failure:{[weak self]retry in self?.play.launchFailed(retry:retry)},onRestore:{[weak self]in
      guard let self else{return};self.heroLease=nil;self.play.endLoading();for button in [self.options,self.backButton]{button?.launchFading=false;button?.suppressActions=false};self.backButton.isEnabled=backEnabled;self.lastWidth = -1;self.render();self.performLayout()
    },onDiscard:{[weak self]in guard let self else{return};self.heroLease=nil;self.play.endLoading()})
    heroLease=lease;return lease
  }
  var heroIdentitySnapshot:(hero:ObjectIdentifier,picture:ObjectIdentifier,primary:ObjectIdentifier,caption:String,loading:Bool,optionsOpacity:CGFloat){(ObjectIdentifier(hero),ObjectIdentifier(hero.picture),ObjectIdentifier(play),play.loadingSnapshot.caption,play.loadingSnapshot.active,options.alphaValue)}
  private func performLayout(){
    guard heroLease?.active != true else{lastWidth=bounds.width;return}
    let fullWidth=max(280,bounds.width),padding:CGFloat=32,width=max(216,fullWidth-padding*2);lastWidth=bounds.width
    let narrow=fullWidth<840,heroHeight=min(620,max(narrow ? 440:390,fullWidth*0.40))
    hero.frame=CGRect(x:0,y:0,width:fullWidth,height:heroHeight)
    layoutHero(size:hero.bounds.size,launching:false)
    let bodyY=heroHeight+28,gap:CGFloat=28,panelWidth=narrow ? width:min(360,max(286,width*0.32)),descriptionWidth=narrow ? width:max(220,width-panelWidth-gap)
    aboutHeading.frame=CGRect(x:padding,y:bodyY,width:descriptionWidth,height:28)
    let aboutHeight=max(32,labelHeight(about,descriptionWidth));about.frame=CGRect(x:padding,y:bodyY+42,width:descriptionWidth,height:aboutHeight)
    var nextLeftY = about.frame.maxY
    if !dlcHeading.isHidden {
      dlcHeading.frame = CGRect(x: padding, y: nextLeftY + 28, width: descriptionWidth, height: 26)
      let dlcHeight = max(24, labelHeight(dlcList, descriptionWidth))
      dlcList.frame = CGRect(x: padding, y: dlcHeading.frame.maxY + 10, width: descriptionWidth, height: dlcHeight)
      nextLeftY = dlcList.frame.maxY
    }
    let panelX=narrow ? padding:fullWidth-padding-panelWidth,panelY=narrow ? nextLeftY+28:bodyY
    let inner=panelWidth-40
    detailHeading.frame=CGRect(x:20,y:20,width:inner,height:28)
    var y:CGFloat=64
    versionLabel.frame=CGRect(x:20,y:y,width:inner,height:20);y+=32
    if !storageLabel.isHidden{let height=max(22,labelHeight(storageLabel,inner));storageLabel.frame=CGRect(x:20,y:y,width:inner,height:height);y+=height+22}
    let factsHeight=max(24,labelHeight(facts,inner));facts.frame=CGRect(x:20,y:y,width:inner,height:factsHeight);y+=factsHeight+22
    let statusHeight=max(20,labelHeight(status,inner));status.frame=CGRect(x:20,y:y,width:inner,height:statusHeight);y+=statusHeight+18
    if !progress.isHidden{progress.frame=CGRect(x:20,y:y,width:inner,height:10);y+=22;if currentJob != nil{control.frame=CGRect(x:20,y:y,width:min(180,inner),height:38);y+=52}}
    detailPanel.frame=CGRect(x:panelX,y:panelY,width:panelWidth,height:y+8)
    let total=max(nextLeftY,detailPanel.frame.maxY)+32
    if abs(frame.height-total)>0.5{setFrameSize(NSSize(width:bounds.width,height:total));NotificationCenter.default.post(name:.readyDialogContentLayoutChanged,object:self)}
  }
}
