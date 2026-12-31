// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreImage
import CryptoKit
import LauncherCore
import ReadyHostedView
import QuartzCore
import Darwin

/// Native AppKit fullscreen belongs to Ready, rather than to one game. A
/// completed/failed game returns to the same NSWindow in the same fullscreen
/// Space. Display capture, shielding levels and manual display-fill are not used.
@MainActor final class HostedWindowPlacement {
  /// This small driver makes the real notification/cancellation state machine
  /// testable without taking a display or changing an actual macOS Space.
  struct Driver {
    let notificationObject:AnyObject
    let isFullscreen:()->Bool
    let configure:()->Void
    let toggle:()->Void
    let restore:()->Void
  }
  enum Failure:Error {case busy,failed,timeout,cancelled,closed}
  private let driver:Driver
  private let center:NotificationCenter
  private let timeout:TimeInterval
  private var observers=[NSObjectProtocol]()
  private var deadline:DispatchWorkItem?
  private var pending:(id:UUID,completion:(Result<Void,Error>)->Void)?
  private var entering=false
  private var exiting=false
  private var uncertainTransition=false
  private var exitRequested=false
  var isFullscreen:Bool {driver.isFullscreen() && !entering && !exiting}
  var isFullscreenOrEntering:Bool {driver.isFullscreen() || entering || exiting}

  convenience init(window:NSWindow){
    let collection=window.collectionBehavior
    self.init(driver:Driver(notificationObject:window,
      isFullscreen:{[weak window] in window?.styleMask.contains(.fullScreen)==true},
      configure:{[weak window] in
        guard let window else{return}
        var behavior=window.collectionBehavior
        behavior.subtract([.fullScreenAuxiliary,.fullScreenNone,.canJoinAllSpaces,.moveToActiveSpace,.fullScreenAllowsTiling])
        behavior.formUnion([.fullScreenPrimary,.fullScreenDisallowsTiling])
        window.collectionBehavior=behavior
        window.styleMask.insert(.fullSizeContentView)
        window.titleVisibility = .hidden;window.titlebarAppearsTransparent=true
        window.isOpaque=true;window.backgroundColor = .black
      },
      toggle:{[weak window] in window?.toggleFullScreen(nil)},
      restore:{[weak window] in window?.collectionBehavior=collection}))
  }
  init(driver:Driver,center:NotificationCenter = .default,timeout:TimeInterval=10){
    self.driver=driver;self.center=center;self.timeout=timeout
    observe(NSWindow.willEnterFullScreenNotification){[weak self] in self?.entering=true}
    observe(NSWindow.didEnterFullScreenNotification){[weak self] in
      guard let self else{return}
      self.entering=false;self.exiting=false;self.uncertainTransition=false
      guard self.driver.isFullscreen() else{self.complete(.failure(Failure.failed));return}
      if self.exitRequested {
        self.complete(.failure(Failure.cancelled))
        DispatchQueue.main.async{[weak self] in self?.toggleExitIfNeeded()}
      }else{self.complete(.success(()))}
    }
    observe(NSWindow.willExitFullScreenNotification){[weak self] in self?.exiting=true}
    observe(NSWindow.didExitFullScreenNotification){[weak self] in
      guard let self else{return}
      self.entering=false;self.exiting=false;self.uncertainTransition=false;self.exitRequested=false
      self.driver.restore();self.complete(.failure(Failure.cancelled))
    }
    observe(NSWindow.willCloseNotification){[weak self] in self?.complete(.failure(Failure.closed))}
  }
  deinit{deadline?.cancel();for observer in observers{center.removeObserver(observer)}}
  private func observe(_ name:Notification.Name,_ body:@escaping()->Void){
    observers.append(center.addObserver(forName:name,object:driver.notificationObject,queue:.main){_ in
      MainActor.assumeIsolated{body()}
    })
  }
  /// Start Ready's own native Space at the user's launch click. No admission
  /// request is consumed: the game host may join the in-flight notification later.
  func beginForLaunch(){
    guard !isFullscreenOrEntering,pending==nil,!exitRequested,!uncertainTransition else{return}
    driver.configure();entering=true;driver.toggle()
  }
  @discardableResult func enter(completion:@escaping(Result<Void,Error>)->Void)->UUID {
    let id=UUID()
    guard pending==nil,!exitRequested,!uncertainTransition,!exiting else{
      DispatchQueue.main.async{completion(.failure(Failure.busy))};return id
    }
    pending=(id,completion)
    if driver.isFullscreen(),!entering{complete(.success(()));return id}
    driver.configure()
    let deadline=DispatchWorkItem{[weak self] in
      guard let self,self.pending?.id==id else{return}
      self.uncertainTransition=self.entering
      self.complete(.failure(Failure.timeout))
    }
    self.deadline=deadline
    DispatchQueue.main.asyncAfter(deadline:.now()+timeout,execute:deadline)
    if !entering{entering=true;driver.toggle()}
    return id
  }
  func cancelPending(_ id:UUID?){
    guard let id,pending?.id==id else{return};complete(.failure(Failure.cancelled))
  }
  /// NSWindowDelegate supplies failures; AppKit has no matching failure
  /// notification. A failed transition never authorizes host creation.
  func failedToEnter(){
    entering=false;uncertainTransition=false;exitRequested=false
    driver.restore();complete(.failure(Failure.failed))
  }
  func failedToExit(){exiting=false;exitRequested=false}
  /// Explicit fullscreen exit. A transition already in flight must finish before
  /// asking AppKit to reverse it; cancelling a game alone does not exit Ready.
  func restore(){
    if exitRequested{return};exitRequested=true
    complete(.failure(Failure.cancelled))
    if !entering && !exiting{toggleExitIfNeeded()}
  }
  private func toggleExitIfNeeded(){
    guard exitRequested else{return}
    if driver.isFullscreen(){driver.toggle()}
    else{exitRequested=false;driver.restore()}
  }
  private func complete(_ result:Result<Void,Error>){
    guard let pending else{return};self.pending=nil
    deadline?.cancel();deadline=nil
    DispatchQueue.main.async{pending.completion(result)}
  }
}

/// Native remote-layer or experimental direct-surface presentation in Ready.
/// This controller never starts/authenticates a game or adopts another window.
@MainActor final class HostedGamePresentationController {
  private weak var window:NSWindow?
  private weak var canvas:MetalCanvas?
  private var handle:RHGHostRef?
  private var linuxView: ReadyLinuxGameView?
  /// Holds the C callback context while RHGHost owns it. SessionManager drains
  /// this owner before `stop()` destroys the host.
  private var externalFrameUploadClient:ReadyIOSurfaceUploadClient?
  private var pending:((Result<SessionGamePresentation?,Error>)->Void)?
  private var activating=false
  private var wineProducerDeadline:DispatchWorkItem?
  private var wineProducerSpawned=false
  private let wineProducerTimeout:TimeInterval
  private let winePresentationVisible:(()->Bool)?
  private var wineVisibleRemaining:TimeInterval=0,wineVisibilityChecked:TimeInterval=0
  private var winePreviouslyVisible=false
  private let placement:HostedWindowPlacement
  private weak var hostView:NSView?
  private(set) var isLoading=true
  private var transitionGeneration=UUID()
  private var exclusiveRequested=false
  private var placementRequest:UUID?
  private var pointerObservers=[NSObjectProtocol]()
  private var fullscreenTransitioning=false
  private var diagnostics:URL?
  private var onFailure:((Error)->Void)?
  private var onFirstFrame:(()->Void)?
  var onUnconfirmedLinuxFrame:(()->Void)?
  var awaitsLinuxAdmission = false
  private var receivedFrame: Bool?
  private var launchCoverRetired = false
  var onForeground: (() -> Void)?
  var onLaunchCoverRetired: (() -> Void)?
  private var onWindowStage:((UInt32)->Void)?
  private var windowSessions=false,seenWindowUI=false,seenWindowRenderer=false
  private var ownedFocusProbe=false,ownedFocusProbeStarted=false
  private var wineLoadingPresentation:WineLoadingPresentation?
  private var wineCardNavigation:WineWindowCardNavigation?
  private var wineCardKeys:Any?,wineCardConsumed=Set<UInt16>()
  private var wineCardActive:ReadyWineWindowChoice.Identity?
  nonisolated private let wineCardControllerGate:WineCardControllerGate
  private var wineCardRoutingActive=false
  private var captureFacts=[String:Any]()
  private var previousCanvasInteraction:Bool?
  private var previousCanvasAlpha:CGFloat?
  private var previousCanvasLayerOpacity:Float?
  private var previousCanvasLayerZPosition:CGFloat?
  private var foregroundTransition: UUID?
  private var overlay:HostedGameOverlay?
  /// Ready's on-screen counters above the game (RivaTuner-style), when enabled.
  private var performanceOSD:PerformanceOSDView?
  private(set) var monitorOwnsHUD = false
  nonisolated static func monitorDrawsHUD(inputOnly: Bool, streamsToMac: Bool?) -> Bool {
    inputOnly && streamsToMac == false
  }
  private var interfaceContainer:NSView?
  private var interfaceBackdrop: GameOverlayBackdrop?
  private var backdropGeneration=UUID()
  private var backdropResolved=false
  private let captureBackdrop:(NSWindow,@escaping @MainActor(CGImage?)->Void)->Void
  private var liveGPUBlur:Bool
  /// In-process engine: the game keeps presenting while the overlay is open, so the overlay blurs
  /// the live hosted layer itself instead of a snapshot taken when it opened.
  private var liveLayerBlur=false
  private var stopping=false,closingInterfaceLocked=false
  private let preserveInterfaceOnStop:()->Bool
  private(set) var interfaceVisible=false
  private var interfaceTargetVisible=false,interfaceMotionGeneration=UUID()
  private let onShowInterface:(()->Void)?
  private let onHideInterface:(()->Void)?
  private let onInterfaceMove:((Int)->Void)?
  private let onInterfaceConfirm:(()->Void)?
  var displaysLocalShell: () -> Bool = { true }
  var returnFromWebApp: () -> Bool = { false }
  private var onQuit:()->Void
  var onWineWindowsChanged:(()->Void)?
  var wineWindows:[ReadyWineWindowChoice]{
    guard windowSessions,let handle else{return []}
    var snapshot=[RHGHostWineWindow](repeating:RHGHostWineWindow(),count:Int(RHG_HOST_WINE_MAX_WINDOWS))
    let count=RHGHostCopyWineWindows(handle,&snapshot,UInt32(snapshot.count))
    return snapshot.prefix(Int(count)).map{item in
      var title=item.title
      let text=withUnsafePointer(to:&title){$0.withMemoryRebound(to:CChar.self,capacity:128){String(cString:$0)}}
      return ReadyWineWindowChoice(id:.init(pid:item.pid,processVersion:item.processVersion,window:item.windowID,generation:item.generation),title:text,active:item.active,owner:item.ownerID,disabled:item.flags & 16 != 0)
    }
  }
  func focusWineWindow(_ identity:ReadyWineWindowChoice.Identity)->Bool{
    guard windowSessions,!stopping,!closingInterfaceLocked,interfaceVisible,let handle else{return false}
    return RHGHostFocusWineWindow(handle,identity.pid,identity.processVersion,identity.window,identity.generation)
  }
  var active:Bool { handle != nil || linuxView != nil }
  var presentationOverlay: SessionPresentationOverlay {
    SessionPresentationOverlay(
      toggle: { [weak self] in MainActor.assumeIsolated { self?.overlay?.toggle() } },
      move: { [weak self] delta in MainActor.assumeIsolated { self?.overlay?.move(delta) } },
      confirm: { [weak self] in MainActor.assumeIsolated { self?.overlay?.confirm() } },
      resume: { [weak self] in MainActor.assumeIsolated { self?.overlay?.resume() } })
  }
  init(window:NSWindow,canvas:MetalCanvas,placement:HostedWindowPlacement,onFailure:((Error)->Void)?=nil,onFirstFrame:(()->Void)?=nil,onWindowStage:((UInt32)->Void)?=nil,onQuit:@escaping()->Void={},onShowInterface:(()->Void)?=nil,onHideInterface:(()->Void)?=nil,onInterfaceMove:((Int)->Void)?=nil,onInterfaceConfirm:(()->Void)?=nil,captureBackdrop:((NSWindow,@escaping @MainActor(CGImage?)->Void)->Void)?=nil,liveGPUBlur:Bool=false,loadingPresentation:WineLoadingPresentation?=nil,cardControllerGate:WineCardControllerGate?=nil,preserveInterfaceOnStop:@escaping()->Bool={false},wineProducerTimeout:TimeInterval=120,winePresentationVisible:(()->Bool)?=nil){
    self.window=window;self.canvas=canvas;self.placement=placement;self.onFailure=onFailure;self.onFirstFrame=onFirstFrame;self.onWindowStage=onWindowStage
    self.onQuit=onQuit;self.preserveInterfaceOnStop=preserveInterfaceOnStop
    self.wineProducerTimeout=max(0.01,wineProducerTimeout)
    self.winePresentationVisible=winePresentationVisible
    self.onShowInterface=onShowInterface;self.onHideInterface=onHideInterface
    self.onInterfaceMove=onInterfaceMove;self.onInterfaceConfirm=onInterfaceConfirm
    self.liveGPUBlur=liveGPUBlur
    self.wineLoadingPresentation=loadingPresentation;self.wineCardControllerGate=cardControllerGate ?? WineCardControllerGate()
    self.captureBackdrop=captureBackdrop ?? {window,completion in GameBackdropSnapshot.capture(window:window,completion:completion)}
  }

  func prepareLinuxGuest(socketDirectory: URL, guestHost: URL, mode: ReadyLinuxDisplayMode? = nil,
                         modeFollows: Bool = false, requireGameFrame: Bool = false, deferFrameTimeout: Bool = false,
                         presentWithMetal: Bool = false, streamProbe: DisplayLibraryProbe? = nil, onMonitor: Bool = false, residentFrame: ((CGImage) -> Void)? = nil) throws {
    guard !active, pending == nil, !stopping, let window else { throw LauncherError.busy }
    let view = try ReadyLinuxGameView(frame: window.contentLayoutRect, socketDirectory: socketDirectory.path,
                                      guestHostPath: guestHost.path)
    view.requiresGameFrame = requireGameFrame
    view.inputOnly = mode != nil && residentFrame == nil
    view.residentFrame = residentFrame
    if let mode, !modeFollows {
      guard view.configureResidentDisplay(width: mode.width, height: mode.height, refreshHz: mode.refreshHz) else {
        view.stop()
        throw LauncherError.unavailable(loc("La modalità del monitor Direct Display non è supportata dal profilo Linux."))
      }
    }
    do { try streamProbe?.prepareStreamView(view) } catch { view.stop(); throw error }
    // A direct resident monitor draws its own counters. The Mac view
    // remains the input target. Mac video return still needs AppKit.
    monitorOwnsHUD = onMonitor || Self.monitorDrawsHUD(inputOnly: view.inputOnly, streamsToMac: streamProbe?.streamsLinux)
    linuxView = view
    hostView = view
    liveGPUBlur = false
    liveLayerBlur = !monitorOwnsHUD
    captureFacts["renderTransport"] = "linux-guest-frames"
    view.autoresizingMask = [.width, .height]
    view.firstFrame = { [weak self] in self?.firstFrame() }
    if onUnconfirmedLinuxFrame != nil {
      view.renderedFrameUnconfirmed = { [weak self] in self?.firstFrame(confirmed: false) }
    }
    // Keep Ready navigable over the connected producer until its first frame.
    view.isOverlayVisible = true
    mountLoadingCanvas(on: view, in: window)
    if presentWithMetal, !view.enableApplePresentation() {
      FileHandle.standardError.write(Data("READY_LINUX_VIEW metal=unavailable fallback=copy\n".utf8))
    }
    if requireGameFrame && !deferFrameTimeout { armLinuxFrameDeadline() }
  }

  var linuxGuestView: ReadyLinuxGameView? { linuxView }

  func armLinuxFrameDeadline(preparing: Bool = false) {
    guard isLoading, !stopping, receivedFrame == nil, linuxView != nil else { return }
    wineProducerDeadline?.cancel()
    let message = preparing
      ? loc("La preparazione del prefisso Wine Linux ha superato il tempo disponibile.")
      : loc("Ready non ha ricevuto un frame dalla sessione Linux.")
    let timeout = DispatchWorkItem { [weak self] in
      guard let self, self.active, self.isLoading, !self.stopping else { return }
      self.onFailure?(LauncherError.unavailable(message))
    }
    wineProducerDeadline = timeout
    // Wineboot can populate a cold prefix on a slow external volume.
    let interval = preparing ? 600 : wineProducerTimeout
    DispatchQueue.main.asyncAfter(deadline: .now() + interval, execute: timeout)
  }

  #if DEBUG
  private var fixtureReturn: (() -> Void)?

  func exerciseLinuxGuestOverlay(windowNumber: Int, session: SessionManager) {
    if openLinuxFixtureMenu(windowNumber: windowNumber, session: session) {
      resumeLinuxFixture(windowNumber: windowNumber, session: session)
    }
  }

  func openLinuxFixtureMenu(windowNumber: Int, session: SessionManager) -> Bool {
    guard let linuxView, let window, overlay != nil, !isLoading,
          window.windowNumber == windowNumber, window.contentView === linuxView,
          linuxView.hasPresentedFrame else { return false }
    session.overlayToggle()
    return interfaceVisible && linuxView.isOverlayVisible && linuxView.window === window &&
      canvas?.window === window && window.windowNumber == windowNumber
  }

  func resumeLinuxFixture(windowNumber: Int, session: SessionManager) {
    guard let linuxView, let window, interfaceVisible else { return }
    fixtureReturn = { [weak self, weak linuxView, weak window] in
      guard let self, let linuxView, let window else { return }
      self.verifyLinuxFixtureReturn(windowNumber: windowNumber, linuxView: linuxView, window: window)
    }
    session.resume()
  }

  private func verifyLinuxFixtureReturn(windowNumber: Int, linuxView: ReadyLinuxGameView, window: NSWindow) {
    guard !interfaceVisible, !linuxView.isOverlayVisible, window.contentView === linuxView,
          window.windowNumber == windowNumber else { return }
    if CommandLine.arguments.contains("--exercise-linux-apple-requests") ||
       CommandLine.arguments.contains("--exercise-linux-resident-requests") {
      // AppKit commits the responder after becomeFirstResponder returns.
      // Let the view send its queued WSD focus before synthesizing input.
      if !window.isKeyWindow {
        NSApp.activate(ignoringOtherApps: true)
        window.makeKeyAndOrderFront(nil)
      }
      DispatchQueue.main.async { [weak self, weak window, weak linuxView] in
        guard let self, let window, let linuxView, self.linuxView === linuxView,
              window.contentView === linuxView, !self.interfaceVisible, !linuxView.isOverlayVisible else { return }
        guard window.isKeyWindow, window.firstResponder === linuxView else {
          FileHandle.standardError.write(Data("READY_RESIDENT_FIXTURE input=unfocused key=\(window.isKeyWindow) responder=\(window.firstResponder === linuxView)\n".utf8))
          return
        }
        // Private development probe only. Deliver exclusively to the fixture
        // view, without posting a system-wide event or moving the real pointer.
        let center = linuxView.convert(NSPoint(x: linuxView.bounds.midX, y: linuxView.bounds.midY), to: nil)
        for down in [true, false] {
          if let key = NSEvent.keyEvent(with: down ? .keyDown : .keyUp, location: center,
            modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: windowNumber,
            context: nil, characters: "a", charactersIgnoringModifiers: "a", isARepeat: false, keyCode: 0) {
            if down { linuxView.keyDown(with: key) } else { linuxView.keyUp(with: key) }
          }
          if let button = NSEvent.mouseEvent(with: down ? .leftMouseDown : .leftMouseUp, location: center,
            modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime, windowNumber: windowNumber,
            context: nil, eventNumber: 1, clickCount: 1, pressure: down ? 1 : 0) {
            if down { linuxView.mouseDown(with: button) } else { linuxView.mouseUp(with: button) }
          }
        }
      }
    }
    FileHandle.standardOutput.write(Data("READY_LINUX_GUEST_OVERLAY_ROUND_TRIP\n".utf8))
  }
  #endif

  func prepare(executable:URL,shim:URL,diagnostics:URL,metalHUD:Bool,exclusive:Bool=false,remoteLayer:Bool=false,
               wineBinding:SessionWinePresentationBinding?=nil,nativeWindows:Bool=false,
               engineBinding:SessionEnginePresentationBinding?=nil,
               frameUploadClient:ReadyIOSurfaceUploadClient?=nil,
               frameUploadLease:SessionLocalAppleExternalOutputLease?=nil,
               metricsRecording:Bool=false, externalMetal: Bool = false, nativeMetalRegistryID: UInt64? = nil,
               completion:@escaping(Result<SessionGamePresentation?,Error>)->Void) {
    guard pending==nil,!active,let window else {
      completion(.failure(LauncherError.busy));return
    }
    guard executable.path.hasPrefix("/"),FileManager.default.isExecutableFile(atPath:executable.path),
      shim.path.hasPrefix("/"),FileManager.default.fileExists(atPath:shim.path) else {
      completion(.failure(LauncherError.unavailable(loc("Il prototipo della finestra condivisa non è installato."))));return
    }
    let digest:String
    do{digest=try Self.hash(shim)}catch{completion(.failure(error));return}
    self.diagnostics=diagnostics;self.exclusiveRequested=exclusive
    captureFacts["renderTransport"]=remoteLayer ? "remote-layer":"surface"
    pending=completion
    let originalWindowNumber=window.windowNumber
    let activate={ [weak self] in
      guard let self,!self.activating,self.pending != nil,let window=self.window else{return}
      guard self.placement.isFullscreen else{
        self.finish(.failure(LauncherError.unavailable(loc("Ready ha lasciato lo Space a schermo intero prima dell’avvio."))));return
      }
      self.activating=true;self.placementRequest=nil
      let placement:[String:Any] = ["schema":1,"mode":"existing-window-native-fullscreen-space",
        "windowBefore":originalWindowNumber,"windowAfter":window.windowNumber,
        "windowResourcePreserved":originalWindowNumber==window.windowNumber,
        "nativeFullscreenSpace":window.styleMask.contains(.fullScreen),
        "coversDisplay":window.screen.map{window.frame==($0.frame)} ?? false,
        "displayCaptureUsed":false,"captureSuppressedForNativeSpace":exclusive]
      if let data=try?JSONSerialization.data(withJSONObject:placement,options:[.sortedKeys]) {
        try?AtomicFile.writePrivate(data,to:diagnostics.appendingPathExtension("placement.json"))
      }
      let host = remoteLayer ? RHGHostCreateRemote(Unmanaged.passUnretained(window).toOpaque(),nativeMetalRegistryID ?? self.canvas?.device.registryID ?? 0,executable.path,diagnostics.path)
        : RHGHostCreate(Unmanaged.passUnretained(window).toOpaque(),metalHUD,executable.path,diagnostics.path)
      guard let host else {
        self.finish(.failure(LauncherError.unavailable(loc("La superficie diretta di Ready non è disponibile."))));return
      }
      if let nativeMetalRegistryID, !RHGHostRequireMetalDevice(host, nativeMetalRegistryID) {
        RHGHostDestroy(host)
        self.finish(.failure(NativeGamePreflight.Failure.unsupportedGraphics))
        return
      }
      if externalMetal && !RHGHostEnableExternalMetal(host) {
        RHGHostDestroy(host)
        self.finish(.failure(LauncherError.unavailable(loc("La superficie diretta di Ready non è disponibile."))))
        return
      }
      // Wine processes may run through hard links of their loader: admit the file, not the spelling.
      if (wineBinding != nil || engineBinding != nil) && !RHGHostAllowWineLoaderAliases(host) {
        RHGHostStop(host);RHGHostDestroy(host)
        self.finish(.failure(LauncherError.invalid(loc("Identità del loader Wine non valida."))));return
      }
      guard let rawView=RHGHostGetView(host),let service=RHGHostService(host),let nonce=RHGHostNonce(host) else{
        RHGHostStop(host);RHGHostDestroy(host)
        self.finish(.failure(LauncherError.unavailable(loc("La superficie diretta di Ready non è disponibile."))));return
      }
      self.handle=host
      self.windowSessions=wineBinding?.windowSessions==true || nativeWindows
      if frameUploadClient != nil && !self.windowSessions {
        RHGHostStop(host);RHGHostDestroy(host);self.handle=nil
        self.finish(.failure(LauncherError.unavailable(loc("The Wine runtime lacks the remote window-session handoff required by the external frame provider."))))
        return
      }
      if self.windowSessions {
        if let frameUploadClient {
          // Register before enabling the Wine window-session scene. That COW
          // API switches the host into external-only mode before the producer
          // connects and suppresses the local CALayerHost path.
          guard frameUploadClient.attach(toWineHost:host) else {
            RHGHostStop(host);RHGHostDestroy(host);self.handle=nil
            self.finish(.failure(LauncherError.unavailable(loc("ReadyHostedView rejected the external Wine frame receiver."))))
            return
          }
          self.externalFrameUploadClient=frameUploadClient
        } else {
          guard RHGHostEnableWineWindowSession(host) else{self.finish(.failure(LauncherError.unavailable(loc("La gestione delle finestre Wine non è disponibile."))));return}
        }
        RHGHostSetWineCardPresentation(host,true)
        RHGHostSetWineWindowsChangedCallback(host,Unmanaged.passUnretained(self).toOpaque(),{context in
          guard let context else{return}
          MainActor.assumeIsolated{let owner=Unmanaged<HostedGamePresentationController>.fromOpaque(context).takeUnretainedValue();owner.updateWineCards();owner.onWineWindowsChanged?()}
        })
        RHGHostSetSurfaceAvailabilityCallback(host,Unmanaged.passUnretained(self).toOpaque(),{context,kind in
          guard let context else{return}
          MainActor.assumeIsolated{Unmanaged<HostedGamePresentationController>.fromOpaque(context).takeUnretainedValue().windowSurfaceChanged(kind)}
        })
      }
      RHGHostSetOverlayGPUBlurEnabled(host,liveGPUBlur)
      do {
        RHGHostSetOverlayBlurReadyCallback(host,Unmanaged.passUnretained(self).toOpaque(),{context in
          guard let context else{return}
          MainActor.assumeIsolated{Unmanaged<HostedGamePresentationController>.fromOpaque(context).takeUnretainedValue().gpuBackdropReady()}
        })
      }
      RHGHostSetOverlayBlurUnavailableCallback(host,Unmanaged.passUnretained(self).toOpaque(),{context in
        guard let context else{return};MainActor.assumeIsolated{Unmanaged<HostedGamePresentationController>.fromOpaque(context).takeUnretainedValue().gpuBackdropUnavailable()}
      })
      self.armPointerObservers()
      RHGHostSetFirstFrameCallback(host,Unmanaged.passUnretained(self).toOpaque(),{context in
        guard let context else{return}
        MainActor.assumeIsolated{Unmanaged<HostedGamePresentationController>.fromOpaque(context).takeUnretainedValue().firstFrame()}
      })
      let view=Unmanaged<NSView>.fromOpaque(rawView).takeUnretainedValue()
      view.frame=window.contentView.map{NSRect(origin:.zero,size:$0.frame.size)} ?? window.contentLayoutRect
      view.autoresizingMask=[.width,.height]
      view.layer?.cornerRadius=0;view.layer?.maskedCorners=[]
      self.hostView=view
      self.mountLoadingCanvas(on: view, in: window)
      window.acceptsMouseMovedEvents=true
      if self.windowSessions,let presentation=self.wineLoadingPresentation {
        let loading=presentation.wineLoadingView
        loading.removeFromSuperview()
        let stage=view.interfaceStage(zPosition: -50000)
        loading.frame=stage.bounds;loading.autoresizingMask=[.width,.height]
        loading.wantsLayer=true;loading.alphaValue=0.98;loading.layer?.opacity=0.98;loading.layer?.zPosition = -50000
        stage.addSubview(loading);presentation.setWineWindowsVisible(false)
        window.makeFirstResponder(loading)
        self.updateWineControllerRouting()
        // The original complete loading view now covers the pending context.
        // Keep only one translucent cover, so the first Metal frame can present.
        if let canvas=self.canvas,canvas.superview===view{canvas.removeFromSuperview()}
      }
      view.layoutSubtreeIfNeeded();window.displayIfNeeded();CATransaction.flush()
      var environment=["READY_HOSTED_GAME_SERVICE":String(cString:service),
        "READY_HOSTED_GAME_NONCE":String(cString:nonce),"MTL_HUD_ENABLED":remoteLayer&&metalHUD ? "1":"0"]
      if let mode = ProcessInfo.processInfo.environment["READY_METRICS_MODE"] {
        environment["READY_METRICS_MODE"] = mode
      } else if CommandLine.arguments.contains("--ready-metrics-hud") {
        environment["READY_METRICS_MODE"] = "2"
      } else if metricsRecording || CommandLine.arguments.contains("--ready-metrics") {
        environment["READY_METRICS_MODE"] = "1"
      } else {
        environment["READY_METRICS_MODE"] = "0"
      }
      let recPathCandidate = diagnostics.deletingLastPathComponent().appendingPathComponent("ready-metrics-"+diagnostics.deletingPathExtension().lastPathComponent.replacingOccurrences(of:"hosted-game-",with:"")+".jsonl").path
      environment["READY_METRICS_RECORDING_PATH"] = recPathCandidate
      if let rec = ProcessInfo.processInfo.environment["READY_METRICS_RECORDING"] {
        environment["READY_METRICS_RECORDING"] = rec
      } else if metricsRecording || CommandLine.arguments.contains("--ready-metrics-recording") || CommandLine.arguments.contains("--ready-metrics") {
        environment["READY_METRICS_RECORDING"] = recPathCandidate
      } else {
        environment["READY_METRICS_RECORDING"] = "0"
      }
      if remoteLayer {
        environment["READY_HOSTED_GAME_TRANSPORT"]="remote-layer"
        environment["MTL_HUD_LOG_ENABLED"]="0"
        environment["MTL_HUD_DISABLE_MENU_BAR"]="1"
      }
      if nativeWindows{environment["READY_NATIVE_WINDOW_SESSION"]="1"}
      if nativeWindows && CommandLine.arguments.contains("--native-window-diagnostics"){environment["READY_NATIVE_WINDOW_TRACE"]="1"}
      if let wine=wineBinding {
        environment["READY_WINE_HOSTED"]="1"
        if wine.windowSessions{environment["READY_WINE_HOSTED_WINDOWS"]="1"}
        environment["READY_WINE_HOSTED_PE"]="Z:"+wine.windowsExecutable.path.replacingOccurrences(of:"/",with:"\\")
        environment["READY_WINE_HOSTED_BRIDGE"]=shim.path
      }
      if let engine=engineBinding {
        self.liveLayerBlur=true
        environment["READY_WINE_HOSTED"]="1"
        environment["READY_WINE_HOSTED_PE"]=engine.hostedPE
        environment["READY_WINE_HOSTED_BRIDGE"]=shim.path
      }
      let lease=SessionGamePresentation(environment:environment,shim:shim,shimSHA256:digest,
        keepLauncherWindow:true,stop:{[weak self]in MainActor.assumeIsolated{self?.stop()}},
        overlay:self.presentationOverlay,wineBinding:wineBinding,
        engineBinding:engineBinding,
        didSpawn:self.windowSessions ? {[weak self]in
          MainActor.assumeIsolated{self?.armWineProducerDeadline()}
        }:nil,localFrameUploadLease:frameUploadLease,
        engineFramesShown:engineBinding == nil ? nil:{[weak self]total in
          MainActor.assumeIsolated{self?.engineFramesShown(total) ?? false}
        })
      self.finish(.success(lease))
    }
    placementRequest=placement.enter{[weak self] result in
      guard let self,self.pending != nil else{return}
      switch result {
      case .success:activate()
      case .failure:
        self.recordCapture(phase:"fullscreen-space-failed")
        self.finish(.failure(LauncherError.unavailable(loc("Ready non è riuscito a entrare nel proprio Space a schermo intero. Riprova al termine della transizione."))))
      }
    }
  }

  private func armWineProducerDeadline(){
    guard !wineProducerSpawned,isLoading,handle != nil,!stopping else{return}
    wineProducerSpawned=true
    wineVisibleRemaining=wineProducerTimeout;wineVisibilityChecked=ProcessInfo.processInfo.systemUptime
    winePreviouslyVisible=canPresentWineFrame()
    scheduleWineProducerDeadlineCheck()
  }
  private func canPresentWineFrame()->Bool {
    if let winePresentationVisible{return winePresentationVisible()}
    guard let window,let hostView,hostView.window===window else{return false}
    return window.isVisible && window.isOnActiveSpace && window.occlusionState.contains(.visible) && !hostView.isHiddenOrHasHiddenAncestor
  }
  private func scheduleWineProducerDeadlineCheck(){
    let interval=min(1,max(0.01,wineProducerTimeout/4))
    let deadline=DispatchWorkItem{[weak self]in
      guard let self,self.isLoading,self.handle != nil,!self.stopping else{return}
      let now=ProcessInfo.processInfo.systemUptime,visible=self.canPresentWineFrame()
      if visible && self.winePreviouslyVisible{
        self.wineVisibleRemaining-=min(max(0,now-self.wineVisibilityChecked),interval*2)
      }
      self.wineVisibilityChecked=now;self.winePreviouslyVisible=visible
      if self.wineVisibleRemaining>0{self.scheduleWineProducerDeadlineCheck();return}
      self.wineProducerDeadline=nil;self.recordCapture(phase:"wine-first-frame-timeout")
      // The session owner stops/reaps the producer before destroying this host.
      self.onFailure?(LauncherError.failed(loc("Il gioco non ha collegato la propria superficie a Ready entro il tempo previsto. Il percorso grafico potrebbe non essere supportato.")))
    }
    wineProducerDeadline=deadline
    DispatchQueue.main.asyncAfter(deadline:.now()+interval,execute:deadline)
  }
  func observeNativeWindow(_ telemetry: GameTelemetrySession) {
    guard let handle, active, isLoading, !stopping else { return }
    RHGHostSetNativeWindowObserver(handle) { [weak telemetry] event in
      telemetry?.nativeWindowFrame(event)
    }
  }

  func enableNativePyrowave() -> Bool {
    guard let handle, active, isLoading, !stopping else { return false }
    return RHGHostEnableNativePyrowave(handle)
  }

  func enableNativeDisplay(_ pciRegistryID: UInt64) -> Bool {
    guard let handle, active, isLoading, !stopping else { return false }
    return RHGHostEnableNativeDisplay(handle, pciRegistryID)
  }

  func resize(){if let handle{RHGHostResize(handle)}}
  /// Called in the transport's first-frame transaction: a positive native
  /// presentation timestamp for remote layers, or a fenced surface PRESENT.
  /// No waiting, hashing or capture is allowed during this UI handoff.
  private var engineFrameBaseline:UInt64?
  /// In-process engine: TOTAL frames its presentation layer has drawn into the
  /// hosted layer, with or without a presentation time (ReadyTelemetry). When
  /// that time never turns positive, as on a virtual or remote display, 30
  /// frames drawn into the attached layer hand over to the game. Returns false
  /// once nothing more is needed.
  func engineFramesShown(_ total:UInt64)->Bool {
    guard isLoading,let handle,!stopping else{return false}
    guard RHGHostRemoteLayerAttached(handle) else{engineFrameBaseline=nil;return true}
    guard let baseline=engineFrameBaseline else{engineFrameBaseline=total;return true}
    guard total>=baseline+30 else{return true}
    recordCapture(phase:"engine-frames-first-frame")
    _=RHGHostAnnounceEngineFirstFrame(handle)
    return false
  }
  func requestLinuxGuestClose() { linuxView?.requestGuestClose() }

  func observeAppleFrames(_ session: GameTelemetrySession) -> Bool {
    guard let view = linuxView, let writer = LinuxAppleFrameWriter(path: session.path) else { return false }
    view.frameAccepted = { stamp in writer.accept(stamp) }
    view.frameDisplayed = { stamp in writer.display(stamp) }
    return true
  }

  func linuxResidentDidPresent() {
    guard isLoading, let linuxView, !stopping else { return }
    linuxView.residentDisplayDidPresent()
    firstFrame()
  }

  private func mountLoadingCanvas(on view: NSView, in window: NSWindow) {
    let responder = window.firstResponder as? NSView
    window.contentView = view
    guard let canvas else { return }
    previousCanvasInteraction = canvas.interactionEnabled
    previousCanvasAlpha = canvas.alphaValue
    previousCanvasLayerOpacity = canvas.layer?.opacity
    previousCanvasLayerZPosition = canvas.layer?.zPosition
    // A fully opaque cover can prevent a remote layer's first present.
    canvas.alphaValue = 0.98
    canvas.layer?.opacity = 0.98
    canvas.layer?.zPosition = 100
    canvas.frame = view.bounds
    canvas.autoresizingMask = [.width, .height]
    view.addSubview(canvas, positioned: .above, relativeTo: nil)
    if let responder, responder.isDescendant(of: canvas) { window.makeFirstResponder(responder) }
    else { window.makeFirstResponder(canvas) }
  }

  private func firstFrame(confirmed:Bool=true){
    guard isLoading,active,!stopping,receivedFrame == nil else{return}
    wineProducerDeadline?.cancel();wineProducerDeadline=nil
    receivedFrame = confirmed
    let report = confirmed ? onFirstFrame : onUnconfirmedLinuxFrame
    onFirstFrame=nil;onUnconfirmedLinuxFrame=nil
    report?()
    if !awaitsLinuxAdmission { admitForeground() }
  }

  func admitForeground() {
    guard let confirmed = receivedFrame, isLoading, active, !stopping else { return }
    isLoading = false
    onForeground?()
    onForeground = nil
    let transition = UUID()
    let duration = 0.23
    // The external display transitions in its own compositor. AppKit only
    // slides and fades the library over game pixels that it actually presents.
    let animate = displaysLocalShell() && canvas?.superview === hostView
      && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
    if animate, let canvas {
      foregroundTransition = transition
      canvas.interactionEnabled = false
      canvas.beginLaunchChromeMotion(start: CACurrentMediaTime(), duration: duration)
      NSAnimationContext.runAnimationGroup { context in
        context.duration = duration
        canvas.animator().alphaValue = 0
      }
    } else {
      finishLoadingCanvas()
    }
    linuxView?.isOverlayVisible = false
    if let hostView, let window {
      if window.isVisible { window.makeKeyAndOrderFront(nil) }
      window.makeFirstResponder(hostView)
    }
    if let hostView, !monitorOwnsHUD, performanceOSD == nil {
      let osd=PerformanceOSDView();hostView.addSubview(osd);performanceOSD=osd
    }
    if ProcessInfo.processInfo.environment["READY_HUD_VERIFY"] == "1" {
      let route = "READY_HUD monitor=\(monitorOwnsHUD ? 1 : 0) appkit_view=\(performanceOSD == nil ? 0 : 1)\n"
      FileHandle.standardError.write(Data(route.utf8))
    }
    if let window,let hostView {
      overlay=HostedGameOverlay(window:window,show:{[weak self]in self?.showInterface() ?? false},
        hide:{[weak self]in self?.hideInterface()},move:{[weak self]in self?.onInterfaceMove?($0)},
        confirm:{[weak self]in self?.onInterfaceConfirm?()},
        returnFromWebApp: { [weak self] in self?.returnFromWebApp() ?? false })
    }
    let generation=transitionGeneration
    DispatchQueue.main.asyncAfter(deadline: .now() + (animate ? duration : 0)) { [weak self] in
      guard let self,self.transitionGeneration==generation,self.active,!self.isLoading else{return}
      if self.foregroundTransition == transition { self.finishLoadingCanvas() }
      // The C CATransaction has now committed. releaseGraphics may wait for the
      // old canvas command buffer, so it deliberately runs outside that commit.
      if !self.interfaceVisible{self.canvas?.releaseGraphics()}
      if !self.windowSessions {
        self.captureFacts["firstValidPresentReceived"]=confirmed
        self.captureFacts["firstDrawableCommitted"]=true
      }
      self.recordCapture(phase:confirmed ? "first-valid-present" : "first-rendered-unconfirmed")
      self.updatePointer()
    }
  }
  private func finishLoadingCanvas() {
    foregroundTransition = nil
    if !launchCoverRetired {
      launchCoverRetired = true
      onLaunchCoverRetired?()
      onLaunchCoverRetired = nil
    }
    if let canvas, canvas.superview === hostView {
      canvas.layer?.removeAnimation(forKey: "opacity")
      canvas.removeFromSuperview()
    }
    restoreCanvasInteraction()
    if !stopping, let hostView, let window { window.makeFirstResponder(hostView) }
  }
  private func windowSurfaceChanged(_ kind:UInt32){
    guard handle != nil,!stopping else{return}
    if kind==2{removeWineCardNavigation()}
    wineLoadingPresentation?.setWineWindowsVisible(kind==1)
    let loadingMounted=hostView.map{wineLoadingPresentation?.wineLoadingView.isDescendant(of:$0)==true} ?? false
    captureFacts["wineOriginalLoadingMounted"]=loadingMounted
    if kind==0,seenWindowUI,!seenWindowRenderer{
      captureFacts["wineSharpLoadingGapRetained"]=loadingMounted
      recordCapture(phase:"wine-ui-waiting-renderer")
    }
    if kind==1 && !seenWindowUI{seenWindowUI=true;captureFacts["firstInteractiveWindowReceived"]=true;onWindowStage?(kind);recordCapture(phase:"first-interactive-window")}
    if kind==2 && !seenWindowRenderer{seenWindowRenderer=true;captureFacts["firstValidPresentReceived"]=true;onWindowStage?(kind);recordCapture(phase:"first-renderer-present")}
    if kind==2{wineLoadingPresentation=nil;scheduleOwnedFocusProbe()}
    if kind==0,!interfaceVisible,let loading=wineLoadingPresentation?.wineLoadingView{window?.makeFirstResponder(loading)}
    updateWineControllerRouting()
    // Zero windows only removes blur. The existing title/loading/Cancel remain.
  }

  var windowCardsVisible:Bool {
    !stopping && !interfaceVisible && (!isLoading || wineLoadingPresentation != nil)
      && handle.map { RHGHostWineCardsActive($0) } == true
  }
  func moveWineCard(_ delta:Int){
    guard windowCardsVisible,let handle else{return}
    _=RHGHostMoveWineCard(handle,Int32(delta));if let bar=wineCardNavigation{window?.makeFirstResponder(bar)}
  }
  func enterWineCard(){guard windowCardsVisible,let hostView else{return};window?.makeFirstResponder(hostView)}
  private func updateWineControllerRouting(){
    let routing = !stopping && !interfaceVisible && (windowCardsVisible || wineLoadingPresentation != nil)
    if routing != wineCardRoutingActive{wineCardRoutingActive=routing;wineCardControllerGate.set(routing)}
  }
  private func updateWineCards(){
    updateWineControllerRouting()
    guard windowCardsVisible,let hostView else{if !interfaceVisible{removeWineCardNavigation()};return}
    let bar:WineWindowCardNavigation
    if let current=wineCardNavigation{bar=current}else{
      bar=WineWindowCardNavigation();bar.onMove={[weak self]in self?.moveWineCard($0)};bar.onEnter={[weak self]in self?.enterWineCard()}
      bar.onCancel={[weak self]in self?.wineLoadingPresentation?.cancelWineLoading()}
      hostView.addSubview(bar);wineCardNavigation=bar
      wineCardKeys=NSEvent.addLocalMonitorForEvents(matching:[.keyDown,.keyUp]){[weak self]event in
        guard let self else{return event}
        return MainActor.assumeIsolated{
          if event.type == .keyUp,self.wineCardConsumed.remove(event.keyCode) != nil{return nil}
          guard self.windowCardsVisible,event.type == .keyDown,event.window===self.window,self.window?.isKeyWindow==true,NSApp.isActive else{return event}
          guard self.wineCardNavigation?.shouldHandleKey(event,navigationFocused:self.window?.firstResponder===self.wineCardNavigation)==true,
            self.wineCardNavigation?.handleKey(event)==true else{return event}
          self.wineCardConsumed.insert(event.keyCode);return nil
        }
      }
    }
    let choices=wineWindows
    let active=choices.first(where:{$0.active})?.id
    if active != wineCardActive{wineCardActive=active;window?.makeFirstResponder(bar)}
  }
  private func removeWineCardNavigation(){
    if let bar=wineCardNavigation,window?.firstResponder===bar,let hostView{window?.makeFirstResponder(hostView)}
    wineCardNavigation?.removeFromSuperview();wineCardNavigation=nil;wineCardActive=nil
    if let wineCardKeys{NSEvent.removeMonitor(wineCardKeys);self.wineCardKeys=nil};wineCardConsumed.removeAll()
  }
  /// Explicit CLI fixture only. Exercises the real overlay and AppKit hide /
  /// unhide paths without screen capture, posted input or a commercial game.
  private func scheduleOwnedFocusProbe(){
    guard !ownedFocusProbeStarted,windowSessions,CommandLine.arguments.contains("--exercise-owned-wine-focus"),let diagnostics else{return}
    let marker=diagnostics.deletingLastPathComponent().deletingLastPathComponent().appendingPathComponent(".ready-owned-wine-frontend-fixture")
    var info=stat()
    guard lstat(marker.path,&info)==0,info.st_uid==getuid(),info.st_mode & mode_t(S_IFMT)==mode_t(S_IFREG),info.st_size<128,
      (try?String(contentsOf:marker))=="Owned CLI-only Wine frontend fixture\n" else{return}
    ownedFocusProbe=true;ownedFocusProbeStarted=true
    let generation=transitionGeneration
    let stages:[(Double,String)]=[(1,"overlay-open"),(2.2,"overlay-close"),(3.3,"app-hide"),(4.6,"app-return"),(5.7,"overlay-open"),(6.9,"overlay-close"),(8,"app-hide"),(9.3,"app-return")]
    for (delay,stage) in stages {
      DispatchQueue.main.asyncAfter(deadline:.now()+delay){[weak self]in
        guard let self,self.transitionGeneration==generation,self.handle != nil,!self.stopping,let window=self.window else{return}
        switch stage {
        case "overlay-open":_=self.showInterface()
        case "overlay-close":self.hideInterface()
        case "app-hide":NSApp.hide(nil)
        default:NSApp.unhide(nil);window.makeKeyAndOrderFront(nil);NSRunningApplication.current.activate(options:[.activateAllWindows,.activateIgnoringOtherApps])
        }
        if let diagnostics=self.diagnostics {
          let stageFile=diagnostics.deletingLastPathComponent().deletingLastPathComponent().appendingPathComponent("owned-focus-stage.txt")
          try?AtomicFile.writePrivate(Data((stage=="overlay-open" ? "1":"0").utf8),to:stageFile)
        }
        var completed=self.captureFacts["ownedFocusStages"]as?[String] ?? [];completed.append(stage);self.captureFacts["ownedFocusStages"]=completed
        self.recordCapture(phase:"owned-focus-stage")
      }
    }
  }
  /// Explicit fullscreen exit uses AppKit's native Space transition. It does
  /// not capture/release a display or change the window's shielding level.
  func leaveFullscreen(){
    fullscreenTransitioning=true
    if let handle{RHGHostSetPointerEnabled(handle,false)}
    placement.restore()
  }
  private func showInterface()->Bool {
    if closingInterfaceLocked{return interfaceVisible}
    guard active,!isLoading,let window,let game=hostView,let canvas else{return false}
    if foregroundTransition != nil {
      finishLoadingCanvas()
      canvas.finishLaunchChrome(restoring: true)
    }
    if windowSessions,let handle{
      liveGPUBlur = displaysLocalShell() && RHGHostWineLiveOverlaySupported(handle)
      RHGHostSetOverlayGPUBlurEnabled(handle,liveGPUBlur)
    }
    if interfaceVisible {
      guard !interfaceTargetVisible else { return false }
      if let handle, liveGPUBlur {
        interfaceTargetVisible=true
        RHGHostRequestOverlayTransition(handle,true)
        return true
      }
      guard interfaceContainer != nil, displaysLocalShell() else { return false }
      animateLocalHome(visible: true)
      return true
    }
    interfaceVisible=true;interfaceTargetVisible=true
    if wineCardRoutingActive{wineCardRoutingActive=false;wineCardControllerGate.set(false)}
    wineCardNavigation?.isHidden=true
    if let handle{RHGHostSetOverlayVisible(handle,true)}
    linuxView?.isOverlayVisible = true
    let generation=UUID();backdropGeneration=generation;backdropResolved=false
    let finish:@MainActor(CGImage?)->Void = { [weak self,weak window,weak game,weak canvas] image in
      guard let self,let window,let game,let canvas,self.interfaceVisible,
        self.backdropGeneration==generation,!self.backdropResolved,self.hostView===game,self.active else{return}
      self.backdropResolved=true
      self.mountInterface(window:window,game:game,canvas:canvas,image:image)
    }
    // The hosted Metal and remote layers can be filtered in place. Capture
    // our own window only for hosts that need a still image.
    if !displaysLocalShell() || windowSessions || liveGPUBlur || ownedFocusProbe || liveLayerBlur || linuxView != nil {
      finish(nil)
    }else{captureBackdrop(window,finish)}
    DispatchQueue.main.asyncAfter(deadline:.now()+1.5){finish(nil)}
    return true
  }
  private func mountInterface(window:NSWindow,game:NSView,canvas:MetalCanvas,image:CGImage?){
    performanceOSD?.suspended=true
    let local = displaysLocalShell()
    CATransaction.begin();CATransaction.setDisableActions(true)
    defer{CATransaction.commit()}
    let bounds=game.bounds
    let container=NSView(frame:bounds);container.autoresizingMask=[.width,.height]
    game.removeFromSuperview();window.contentView=container
    game.frame=container.bounds;game.autoresizingMask=[.width,.height];container.addSubview(game)
    let backdrop = local ? GameOverlayBackdrop(frame: container.bounds, image: image, producerBlur: liveGPUBlur,
                                               live: liveLayerBlur || windowSessions) : nil
    if let backdrop {
      backdrop.alphaValue=0
      container.addSubview(backdrop)
    }
    canvas.frame=container.bounds;canvas.autoresizingMask=[.width,.height]
    canvas.alphaValue = !local || liveGPUBlur ? 1 : 0
    container.addSubview(canvas)
    interfaceContainer=container;interfaceBackdrop=backdrop
    if liveGPUBlur,let handle,let backdrop{RHGHostSetOverlayBlurPlaceholderView(handle,Unmanaged.passUnretained(backdrop).toOpaque())}
    if liveGPUBlur {
      canvas.prepareOverlayChrome{[weak self]in
        guard let self,!self.closingInterfaceLocked,self.interfaceVisible,self.interfaceTargetVisible,let handle=self.handle else{return}
        RHGHostSetOverlayUIReady(handle,true)
      }
    }
    onShowInterface?()
    guard interfaceVisible,active,hostView===game else{return}
    if liveGPUBlur{canvas.interactionEnabled=false}
    window.makeFirstResponder(canvas)
    container.layoutSubtreeIfNeeded()
    if local { canvas.renderDisplayTick() }
    if local && !liveGPUBlur { animateLocalHome(visible: true) }
  }
  func beginClosingInterface(){
    closingInterfaceLocked=true;interfaceTargetVisible=true;interfaceMotionGeneration=UUID();backdropGeneration=UUID();backdropResolved=true
    canvas?.cancelOverlayChromeMotion();interfaceBackdrop?.layer?.contents=nil
    if let canvas,canvas.window===window{
      canvas.layer?.removeAllAnimations();canvas.alphaValue=1;canvas.interactionEnabled=false
      canvas.wantsLayer=true;canvas.layer?.backgroundColor=NSColor.black.cgColor
    }
    if let handle{RHGHostSetPointerEnabled(handle,false)}
    linuxView?.isOverlayVisible = true
  }
  private func hideInterface(){
    if closingInterfaceLocked || preserveInterfaceOnStop(){return}
    if interfaceVisible,liveGPUBlur,!stopping {
      guard interfaceTargetVisible,let handle else{return}
      interfaceTargetVisible=false;canvas?.interactionEnabled=false
      RHGHostRequestOverlayTransition(handle,false);return
    }
    if interfaceVisible, !stopping, displaysLocalShell(), interfaceContainer != nil {
      animateLocalHome(visible: false)
      return
    }
    finishInterfaceHide()
  }

  private func animateLocalHome(visible: Bool) {
    guard let canvas else { if !visible { finishInterfaceHide() }; return }
    interfaceTargetVisible = visible
    let motion = UUID()
    interfaceMotionGeneration = motion
    if NSWorkspace.shared.accessibilityDisplayShouldReduceMotion {
      if visible {
        canvas.alphaValue = 1
        canvas.interactionEnabled = true
        interfaceBackdrop?.alphaValue = 1
      } else {
        finishInterfaceHide()
      }
      return
    }
    let start = CACurrentMediaTime()
    let duration = 0.20
    if visible {
      // The first entrance is already transparent. A reversal samples the
      // outgoing chrome curve and carries its progress into the return.
      if canvas.launchChromeSnapshot.active { canvas.beginReturnChromeMotion(start: start, duration: duration) }
      else { canvas.animateHomeEntrance(start:start,duration:duration) }
      canvas.interactionEnabled = true
    } else {
      canvas.interactionEnabled = false
      canvas.beginLaunchChromeMotion(start: start, duration: duration)
    }
    NSAnimationContext.runAnimationGroup({ context in
      context.duration = duration
      canvas.animator().alphaValue = visible ? 1 : 0
      interfaceBackdrop?.animator().alphaValue = visible ? 1 : 0
    }, completionHandler: { [weak self] in
      MainActor.assumeIsolated {
        guard let self, self.interfaceMotionGeneration == motion,
              self.interfaceTargetVisible == visible, !self.closingInterfaceLocked else { return }
        if !visible { self.finishInterfaceHide() }
      }
    })
  }
  private func finishInterfaceHide(preservingCanvas:Bool=false){
    guard interfaceVisible else{return};interfaceVisible=false
    wineCardNavigation?.isHidden=false
    interfaceTargetVisible=false;interfaceMotionGeneration=UUID();canvas?.cancelOverlayChromeMotion()
    canvas?.finishLaunchChrome(restoring: true)
    CATransaction.begin();CATransaction.setDisableActions(true)
    defer{CATransaction.commit()}
    backdropGeneration=UUID();backdropResolved=true
    if let handle{RHGHostSetOverlayBlurPlaceholderView(handle,nil)}
    canvas?.layer?.removeAllAnimations();canvas?.alphaValue=1
    canvas?.removeFromSuperview()
    interfaceBackdrop?.layer?.contents=nil
    interfaceBackdrop?.removeFromSuperview();interfaceBackdrop=nil
    if preservingCanvas,let canvas,let window{
      GameCanvasReturnHandoff.preserve(canvas,in:window)
    }else if let game=hostView,let window {
      game.removeFromSuperview();window.contentView=game
      game.frame=window.contentLayoutRect;game.autoresizingMask=[.width,.height]
    }
    interfaceContainer=nil
    performanceOSD?.suspended=false
    onHideInterface?()
    // Page teardown can restore its saved responder (often the detached Ready
    // canvas). Commit game input ownership only after all UI cleanup callbacks.
    if !stopping,!interfaceVisible,!preservingCanvas,active,let window,let game=hostView,window.contentView===game{
      window.acceptsMouseMovedEvents=true;game.updateTrackingAreas();window.makeFirstResponder(game)
    }
    if !interfaceVisible,let handle{RHGHostSetOverlayVisible(handle,false)}
    if !interfaceVisible,!stopping{linuxView?.isOverlayVisible = false}
    updateWineCards()
    if !interfaceVisible,!windowCardsVisible,let loading=wineLoadingPresentation?.wineLoadingView{window?.makeFirstResponder(loading)}
    updatePointer()
    #if DEBUG
    let returned = fixtureReturn
    fixtureReturn = nil
    if let returned { DispatchQueue.main.async { returned() } }
    #endif
  }
  private func gpuBackdropUnavailable(){
    guard interfaceVisible else{return};liveGPUBlur=false
    if !interfaceTargetVisible{finishInterfaceHide();return}
    interfaceBackdrop?.showGame(blur: !monitorOwnsHUD)
    interfaceBackdrop?.alphaValue=1
    canvas?.animateOverlayChrome(start:CACurrentMediaTime(),from:0,to:1,duration:0.24){[weak self]in self?.canvas?.interactionEnabled=true}
  }
  private func gpuBackdropReady(){
    guard !closingInterfaceLocked,liveGPUBlur,interfaceVisible,let handle,let canvas else{return}
    var curve=RHGOverlayTransition();var epoch:UInt64=0
    guard RHGHostGetOverlayTransition(handle,&curve,&epoch),(curve.to>0)==interfaceTargetVisible else{return}
    // Retain the existing UI backdrop so a later context loss can fall back
    // to a shade without creating another surface or exposing an empty view.
    interfaceBackdrop?.layer?.contents=nil;interfaceBackdrop?.layer?.backgroundColor=NSColor.clear.cgColor;interfaceBackdrop?.alphaValue=0
    let motion=UUID();interfaceMotionGeneration=motion
    canvas.animateOverlayChrome(start:curve.began,from:curve.from,to:curve.to,duration:curve.duration){[weak self]in
      guard let self,!self.closingInterfaceLocked,self.interfaceVisible,self.interfaceMotionGeneration==motion else{return}
      if curve.to==0{self.finishInterfaceHide()}else{self.canvas?.interactionEnabled=true;self.canvas?.refresh()}
    }
    if curve.to==0 {
      let remaining=max(0,curve.began+curve.duration-CACurrentMediaTime())
      DispatchQueue.main.asyncAfter(deadline:.now()+remaining+0.25){[weak self]in
        guard let self,!self.closingInterfaceLocked,self.interfaceVisible,!self.interfaceTargetVisible,self.interfaceMotionGeneration==motion else{return}
        self.finishInterfaceHide()
      }
    }
  }
  func fullscreenTransitionFailed(){
    fullscreenTransitioning=false
    updatePointer()
  }
  func stop(preserveFullscreen:Bool=true){
    wineProducerDeadline?.cancel();wineProducerDeadline=nil
    guard !stopping else{return};stopping=true
    removeWineCardNavigation();wineLoadingPresentation?.endWineHosting();wineLoadingPresentation=nil;updateWineControllerRouting()
    transitionGeneration=UUID()
    #if DEBUG
    fixtureReturn = nil
    #endif
    if foregroundTransition != nil { finishLoadingCanvas() }
    fullscreenTransitioning=true
    placement.cancelPending(placementRequest);placementRequest=nil
    removePointerObservers()
    let preservingCanvas=preserveInterfaceOnStop()
    overlay?.stop();overlay=nil
    performanceOSD?.removeFromSuperview();performanceOSD=nil
    if interfaceVisible{finishInterfaceHide(preservingCanvas:preservingCanvas)}
    if let handle{RHGHostSetOverlayBlurPlaceholderView(handle,nil);RHGHostSetOverlayBlurReadyCallback(handle,nil,nil);RHGHostSetOverlayBlurUnavailableCallback(handle,nil,nil)}
    if preservingCanvas{
      if let previousCanvasLayerZPosition{canvas?.layer?.zPosition=previousCanvasLayerZPosition}
      previousCanvasInteraction=nil;previousCanvasAlpha=nil;previousCanvasLayerOpacity=nil;previousCanvasLayerZPosition=nil;canvas?.interactionEnabled=false
    }
    else{restoreCanvasInteraction()}
    if let canvas,canvas.superview === hostView{canvas.removeFromSuperview()}
    if let client=externalFrameUploadClient {
      // The host barrier can wait for Wine callbacks. Never block AppKit's
      // main thread; retain both host and client until a background owner has
      // proved the callback and remote receiver drain.
      drainFrameUploadClientAndFinishStop(client,preserveFullscreen:preserveFullscreen)
      return
    }
    finishHostStop(preserveFullscreen:preserveFullscreen)
  }

  private func drainFrameUploadClientAndFinishStop(
    _ client:ReadyIOSurfaceUploadClient,preserveFullscreen:Bool
  ) {
    DispatchQueue.global(qos:.utility).async { [self] in
      let drained=client.stopAndDestroyAfterHostCallbacksStopped(timeoutMilliseconds:30_000)
      DispatchQueue.main.async { [self] in
        guard externalFrameUploadClient===client else{return}
        guard drained else {
          // Quarantine retains the client context and RHGHost handle. Retry
          // without releasing the session's callback owner or blocking UI.
          captureFacts["frameUploadTeardownVerified"]=false
          DispatchQueue.main.asyncAfter(deadline:.now()+0.5) { [self] in
            drainFrameUploadClientAndFinishStop(client,preserveFullscreen:preserveFullscreen)
          }
          return
        }
        externalFrameUploadClient=nil
        finishHostStop(preserveFullscreen:preserveFullscreen)
      }
    }
  }

  private func finishHostStop(preserveFullscreen:Bool) {
    linuxView?.stop()
    linuxView = nil
    if let handle{
      RHGHostSetPointerEnabled(handle,false)
      RHGHostSetFirstFrameCallback(handle,nil,nil)
      RHGHostSetNativeWindowObserver(handle, nil)
      RHGHostStop(handle);RHGHostDestroy(handle);self.handle=nil
    }
    hostView=nil
    if pending != nil{finish(.failure(LauncherError.failed(loc("Presentazione condivisa annullata."))))}
    if !preserveFullscreen{placement.restore()}
  }
  private func armPointerObservers(){
    let center=NotificationCenter.default
    for name in [NSApplication.didBecomeActiveNotification,NSApplication.didResignActiveNotification,
      NSWindow.didBecomeKeyNotification,NSWindow.didResignKeyNotification,
      NSWindow.willEnterFullScreenNotification,NSWindow.willExitFullScreenNotification,NSWindow.didExitFullScreenNotification,
      NSWindow.didEnterFullScreenNotification,NSWindow.didChangeOcclusionStateNotification] {
      let object:AnyObject? = (name==NSApplication.didBecomeActiveNotification || name==NSApplication.didResignActiveNotification) ? NSApp:window
      pointerObservers.append(center.addObserver(forName:name,object:object,queue:.main){[weak self] notification in
        MainActor.assumeIsolated {
          if notification.name==NSWindow.willExitFullScreenNotification || notification.name==NSWindow.willEnterFullScreenNotification {
            self?.fullscreenTransitioning=true
            if let handle=self?.handle{RHGHostSetPointerEnabled(handle,false)}
          }else{
            if notification.name==NSWindow.didEnterFullScreenNotification || notification.name==NSWindow.didExitFullScreenNotification{self?.fullscreenTransitioning=false}
            self?.updatePointer()
          }
        }
      })
    }
    for name in [NSWorkspace.sessionDidResignActiveNotification,NSWorkspace.sessionDidBecomeActiveNotification] {
      pointerObservers.append(NSWorkspace.shared.notificationCenter.addObserver(forName:name,object:nil,queue:.main){[weak self] notification in
        MainActor.assumeIsolated {
          if notification.name==NSWorkspace.sessionDidResignActiveNotification {
            if let handle=self?.handle{RHGHostSetPointerEnabled(handle,false)}
          }else{self?.updatePointer()}
        }
      })
    }
    pointerObservers.append(NSWorkspace.shared.notificationCenter.addObserver(
      forName:NSWorkspace.activeSpaceDidChangeNotification,object:nil,queue:.main){[weak self] _ in
        MainActor.assumeIsolated{self?.updatePointer()}
      })
  }
  private func updatePointer(){
    guard let handle else{return}
    let enabled = !isLoading && !fullscreenTransitioning && placement.isFullscreen && window?.styleMask.contains(.fullScreen)==true
      && window?.isOnActiveSpace==true && window?.isKeyWindow==true && NSApp.isActive
    RHGHostSetPointerEnabled(handle,enabled)
  }
  private func removePointerObservers(){
    for observer in pointerObservers {
      NotificationCenter.default.removeObserver(observer)
      NSWorkspace.shared.notificationCenter.removeObserver(observer)
    }
    pointerObservers.removeAll()
  }
  private func restoreCanvasInteraction(){
    if let previousCanvasInteraction{canvas?.interactionEnabled=previousCanvasInteraction;self.previousCanvasInteraction=nil}
    if let previousCanvasAlpha{canvas?.alphaValue=previousCanvasAlpha;self.previousCanvasAlpha=nil}
    if let previousCanvasLayerOpacity{canvas?.layer?.opacity=previousCanvasLayerOpacity;self.previousCanvasLayerOpacity=nil}
    if let previousCanvasLayerZPosition{canvas?.layer?.zPosition=previousCanvasLayerZPosition;self.previousCanvasLayerZPosition=nil}
  }
  private func recordCapture(phase:String){
    guard let diagnostics else{return}
    var facts=captureFacts
    facts["schema"]=1;facts["phase"]=phase;facts["exclusiveRequested"]=exclusiveRequested
    facts["nativeFullscreenSpace"]=window?.styleMask.contains(.fullScreen)==true
    facts["displayCaptureUsed"]=false;facts["captureSuppressedForNativeSpace"]=exclusiveRequested
    // Native fullscreen Space and pointer confinement are separate from display
    // exclusivity and from addPresentedHandler's on-glass observation.
    facts["directDisplayVerified"]=false;facts["onGlassVerified"]=false
    if let data=try?JSONSerialization.data(withJSONObject:facts,options:[.sortedKeys]){
      try?AtomicFile.writePrivate(data,to:diagnostics.appendingPathExtension("display.json"))
    }
  }
  private func finish(_ result:Result<SessionGamePresentation?,Error>){
    guard let callback=pending else{return};pending=nil
    if case .failure=result{
      restoreCanvasInteraction()
      if handle != nil { stop(preserveFullscreen:true) }
    }
    callback(result)
  }
  private static func hash(_ path:URL)throws->String {
    let input=try FileHandle(forReadingFrom:path);defer{try?input.close()}
    var hash=SHA256()
    while let data=try input.read(upToCount:1024*1024),!data.isEmpty{hash.update(data:data)}
    return hash.finalize().map{String(format:"%02x",$0)}.joined()
  }
}

extension AppDelegate {
  @MainActor func prepareLinuxGamePresentation(game: Game, profile: ReadyLinuxWineProfile) throws -> SessionManager.LinuxPresentation {
    try prepareLinuxWindow(gameID: game.id, launchID: profile.generation, host: profile.residentHost ?? profile.host,
                           mode: profile.displayMode, inProcess: profile.runsInProcess, waitForAdmission: true)
  }

  @MainActor func prepareLinuxWindow(gameID: String, launchID: UUID, host: URL, mode: ReadyLinuxDisplayMode?,
                                     inProcess: Bool, waitForAdmission: Bool = false) throws -> SessionManager.LinuxPresentation {
    guard let window, hostedPresentation?.active != true else { throw LauncherError.busy }
    var pattern = Array("/tmp/ready-linux-view.XXXXXX".utf8CString)
    guard let directory = pattern.withUnsafeMutableBufferPointer({
      mkdtemp($0.baseAddress!).map { String(cString: $0) }
    }) else { throw LauncherError.failed(loc("Impossibile creare il socket della finestra Linux.")) }
    guard let canonical = realpath(directory, nil) else {
      try? FileManager.default.removeItem(atPath: directory)
      throw LauncherError.failed(loc("Percorso privato della finestra Linux non disponibile."))
    }
    defer { free(canonical) }
    let sockets = URL(fileURLWithPath: String(cString: canonical), isDirectory: true)
    let title = state.games.first { $0.id == gameID }
    let separate = mode == nil || !inProcess ? nil
      : title.flatMap { ReadyWineRoute.linuxTitle(profile: state.activeProfile, game: $0, root: paths.root) }
    let probe = mode == nil || separate != nil ? nil : displayLibraryProbe
    let placement = hostedWindowPlacement ?? HostedWindowPlacement(window: window)
    let owner = HostedGamePresentationController(window: window, canvas: canvas, placement: placement,
      onFailure: { [weak self] error in
        guard let self, self.activeGameSession?.generation == launchID,
              self.session?.canReportPresentationFailure == true else { return }
        self.session?.failLinuxPresentation(generation: launchID, error: error)
      },
      onFirstFrame: { [weak self] in
        guard self?.activeGameSession?.generation == launchID else { return }
        self?.session?.linuxDisplayDidPresent(generation: launchID)
      },
      onQuit: { [weak self] in _ = self?.requestGameClose(gameID: gameID) },
      onShowInterface: { [weak self, weak probe] in probe?.showLinuxOverlay(true); self?.beginGameInterface(gameID: gameID) },
      onHideInterface: { [weak self, weak probe] in probe?.showLinuxOverlay(false); self?.endGameInterface() },
      onInterfaceMove: { [weak self] delta in self?.moveGameInterfaceSelection(delta) },
      onInterfaceConfirm: { [weak self] in self?.activateGameInterfaceSelection() },
      preserveInterfaceOnStop: { [weak self] in self?.gameCloseState?.preservesInterface == true })
    owner.displaysLocalShell = { [weak self] in self?.gameLibraryIsOnMonitor != true }
    owner.returnFromWebApp = { [weak self] in self?.returnFromWebAppInGameInterface() ?? false }
    owner.awaitsLinuxAdmission = waitForAdmission
    if waitForAdmission {
      owner.onForeground = { [weak self] in
        guard let self, self.activeGameSession?.generation == launchID else { return }
        self.commitGameLaunchToForeground()
        self.finishLaunchSplash()
      }
      owner.onLaunchCoverRetired = { [weak self] in
        guard self?.activeGameSession?.generation == launchID else { return }
        self?.retireGameLaunchCover()
      }
    }
    if inProcess && mode == nil {
      owner.onUnconfirmedLinuxFrame = { [weak self] in
        guard let self, self.activeGameSession?.generation == launchID else { return }
        self.session?.linuxDisplayDidRenderUnconfirmed(generation: launchID)
      }
    }
    do {
      if let mode, separate == nil {
        guard let probe else { throw LauncherError.unavailable(loc("Lo schermo residente è stato scollegato.")) }
        try probe.beginLinuxDisplay(launchID, mode: mode)
      }
      var receiveImage: ((CGImage) -> Void)?
      if mode != nil, !inProcess {
        receiveImage = { [weak probe] image in probe?.submitLinuxFrame(image, generation: launchID) }
      }
      try owner.prepareLinuxGuest(socketDirectory: sockets, guestHost: host, mode: mode, modeFollows: separate?.monitor == true,
                                  requireGameFrame: true, deferFrameTimeout: inProcess, presentWithMetal: inProcess && mode == nil,
                                  streamProbe: probe, onMonitor: separate?.monitor == true, residentFrame: receiveImage)
    } catch {
      probe?.endLinuxDisplay(launchID)
      try? FileManager.default.removeItem(at: sockets)
      throw error
    }
    hostedWindowPlacement = placement
    hostedPresentation = owner
    resumeLaunchSplash()
    // Before any Wine process: the first one decides whether there are controllers.
    let controllers = ControllerSocket(directory: sockets)
    var presentation = SessionManager.LinuxPresentation(
      sockets: sockets, overlay: owner.presentationOverlay,
      releaseResidentFrames: { [weak probe] in
        MainActor.assumeIsolated { probe?.endLinuxDisplay(launchID) }
      }, stop: { [weak self, weak probe, owner] in
        MainActor.assumeIsolated {
          probe?.endLinuxDisplay(launchID)
          owner.stop()
          if self?.hostedPresentation === owner { self?.hostedPresentation = nil }
          controllers?.stop()
          try? FileManager.default.removeItem(at: sockets)
        }
      })
    presentation.admitForeground = { [weak owner] in MainActor.assumeIsolated { owner?.admitForeground() } }
    // A separate Vulkan host always uses PyroWave for Mac output. The
    // resident owner also supports an uncompressed framebuffer.
    if separate?.monitor == false || probe?.streamsPyroWave == true {
      presentation.prepareAudio = { [weak owner] telemetry in
        MainActor.assumeIsolated { owner?.linuxGuestView?.prepareAudioClock(telemetryPath: telemetry.path) }
      }
    }
    if inProcess && mode == nil {
      presentation.renderer = .dxmt
      presentation.installCounters = { [weak owner] telemetry, _ in
        MainActor.assumeIsolated { owner?.observeAppleFrames(telemetry) ?? false }
      }
      let apple = ReadyLinuxAppleOwner()
      presentation.runResident = { [weak owner] request, steam, completion in
        try MainActor.assumeIsolated {
          let reportsProgramStart = try apple.start(launchID, request: request, steam: steam, onProgramStart: { [weak owner] in
            owner?.armLinuxFrameDeadline()
          }, completion: completion)
          owner?.armLinuxFrameDeadline(preparing: reportsProgramStart)
        }
      }
      presentation.stopResident = { [weak owner] in
        MainActor.assumeIsolated {
          owner?.requestLinuxGuestClose()
          DispatchQueue.main.asyncAfter(deadline: .now() + 5) { [weak apple] in apple?.cancel(launchID) }
        }
      }
    } else if let separate, let mode {
      presentation.needsDirectHUD = owner.monitorOwnsHUD
      let wine = ReadyWineProcess(mode: mode, folder: sockets, route: separate)
      wine.onFirstFrame = { [weak self, weak owner] in
        owner?.linuxResidentDidPresent()
        self?.scheduleLinuxMeasurementEnd(launchID)
      }
      presentation.renderer = separate.card == nil ? .vulkan : nil
      presentation.gpuService = separate.service
      presentation.usesNVIDIA = separate.card?.vendorID == 0x10de
      presentation.prepareHost = { caches, telemetry in
        MainActor.assumeIsolated {
          wine.caches = caches
          wine.telemetryPath = telemetry?.path
        }
      }
      presentation.supervisorPID = { MainActor.assumeIsolated { wine.supervisorPID } }
      presentation.installCounters = { telemetry, hud in
        MainActor.assumeIsolated { wine.bindCounters(telemetry, hud: hud) }
      }
      presentation.runResident = { [weak owner] data, steam, completion in
        try MainActor.assumeIsolated {
          guard let view = owner?.linuxGuestView else { throw LauncherError.unavailable(loc("La finestra del gioco è stata chiusa.")) }
          try wine.start(launchID, request: data, steam: steam, view: view, completion: completion)
          owner?.armLinuxFrameDeadline(preparing: true)
        }
      }
      presentation.stopResident = { [weak owner] in
        MainActor.assumeIsolated {
          owner?.requestLinuxGuestClose()
          DispatchQueue.main.asyncAfter(deadline: .now() + 5) { wine.stop() }
        }
      }
    } else if inProcess, let probe {
      presentation.needsDirectHUD = owner.monitorOwnsHUD
      if presentation.needsDirectHUD, ProcessInfo.processInfo.environment["READY_QT_HUD"] == "1" {
        presentation.qtHUD = { [weak probe] bytes in
          probe?.updateQtHUD(launchID, bytes: bytes) ?? false
        }
      }
      presentation.installCounters = { [weak probe] telemetry, hud in
        MainActor.assumeIsolated { probe?.bindLinuxCounters(launchID, telemetry: telemetry, hud: hud) ?? false }
      }
      presentation.runResident = { [weak probe, weak owner] data, steam, completion in
        try MainActor.assumeIsolated {
          guard let probe else { throw LauncherError.unavailable(loc("La libreria residente è stata chiusa.")) }
          try probe.runLinuxTitle(launchID, request: data, steam: steam, onExit: completion)
          owner?.armLinuxFrameDeadline()
        }
      }
      presentation.stopResident = { [weak probe, weak owner] in
        MainActor.assumeIsolated {
          owner?.requestLinuxGuestClose()
          // Give the window a chance to save and close normally first.
          DispatchQueue.main.asyncAfter(deadline: .now() + 5) { [weak probe] in
            probe?.stopLinuxTitle(launchID)
          }
        }
      }
    }
    return presentation
  }

  @MainActor func prepareWineHostedGamePresentation(game:Game,variant:GameVariant,sessionID:UUID,
      plan:LaunchPlan,frameUploadLease:SessionLocalAppleExternalOutputLease?=nil,
      completion:@escaping(Result<SessionGamePresentation?,Error>)->Void){
    guard variant.platform == .windows,let raw=variant.executable else{completion(.success(nil));return}
    let stateRoot=paths.root
    let runtime=RuntimeConfiguration.load(FrontendSupportPaths.configuration(paths:paths,runtimeRoot:runtimeRoot))
    if runtime.isInProcessEngine {
      // ReadyEngine.app: its own Wine hands the game's layer to this window through the bridge
      // bundled in the engine. The external GPU's monitor keeps the same hosting (black view).
      guard frameUploadLease == nil else{
        completion(.failure(LauncherError.unavailable(loc("The in-process engine has no external frame-upload output."))));return
      }
      do {
        let engine=try runtime.selectedBaseWineLoader()
        let entry = URL(fileURLWithPath: raw).resolvingSymlinksInPath()
        let binding=SessionEnginePresentationBinding(engine:engine,
          windowsExecutable: PEImports.presentationImage(for: variant, entry: entry))
        guard FileManager.default.isReadableFile(atPath:binding.bridge.path) else{
          // An engine built before hosted presentation: it shows the game in its own window.
          completion(.success(nil));return
        }
        prepareHostedGamePresentation(game:game,variant:variant,sessionID:sessionID,engineBinding:binding,completion:completion)
      } catch {completion(.failure(error))}
      return
    }
    Task{@MainActor [weak self]in
      let result=await Task.detached(priority:.userInitiated){Result{()->(WineHostedRuntimeBinding,SessionWinePresentationBinding)in
        let selected=try WineHostedRuntimeBinding.load(stateRoot:stateRoot,runtime:runtime,plan:plan,variant:variant)
        return(selected,try selected.presentationBinding(target:URL(fileURLWithPath:raw)))
      }}.value
      guard let self,self.session.isPreparingPresentation(sessionID:sessionID)else{
        completion(.failure(LauncherError.failed(loc("Presentazione Wine annullata."))));return
      }
      switch result{
      case .failure(let error):completion(.failure(error))
      case .success(let (runtime,binding)):
        do {
          var selectedLease = frameUploadLease
          var selectedClient = frameUploadLease?.frameUploadClient
          if let argument = CommandLine.arguments.firstIndex(of:"--ready-iosurface-upload-diagnostic-config") {
            guard frameUploadLease == nil,
              CommandLine.arguments.indices.contains(argument + 1),
              let canvas = self.canvas,
              case .local(let engine) = plan.graphicsExecution,
              engine == .d3dMetal || engine == .dxmtMetal
            else {
              throw LauncherError.invalid(loc("The explicit CPU frame-upload diagnostic needs a local D3DMetal/DXMT game, an unused production client slot, and a config file."))
            }
            selectedLease = try ReadyAppleExternalOutputProviderFactory.makeComponentDiagnosticLease(
              configurationFile:URL(fileURLWithPath:CommandLine.arguments[argument + 1]),
              expectedSourceMetalRegistryID:canvas.device.registryID)
            selectedClient = selectedLease?.frameUploadClient
          }
          let completionAfterDiagnosticDrain: (Result<SessionGamePresentation?,Error>) -> Void = { result in
            if case .failure = result, let lease = selectedLease, lease.isComponentDiagnostic {
              lease.stop { completion(result) }
            } else {
              completion(result)
            }
          }
          self.prepareHostedGamePresentation(game:game,variant:variant,sessionID:sessionID,
            wineRuntime:runtime,wineBinding:binding,frameUploadClient:selectedClient,
            frameUploadLease:selectedLease,
            completion:completionAfterDiagnosticDrain)
        } catch { completion(.failure(error)) }
      }
    }
  }
  @MainActor func prepareHostedGamePresentation(game:Game,variant:GameVariant,sessionID:UUID,
      wineRuntime:WineHostedRuntimeBinding?=nil,wineBinding:SessionWinePresentationBinding?=nil,
      engineBinding:SessionEnginePresentationBinding?=nil,
      frameUploadClient:ReadyIOSurfaceUploadClient?=nil,
      frameUploadLease:SessionLocalAppleExternalOutputLease?=nil,
      completion:@escaping(Result<SessionGamePresentation?,Error>)->Void) {
    let args=CommandLine.arguments
    guard (variant.platform == .macOS && wineRuntime==nil && wineBinding==nil && engineBinding==nil)
      || (variant.platform == .windows && wineRuntime != nil && wineBinding != nil && engineBinding==nil)
      || (variant.platform == .windows && wineRuntime==nil && wineBinding==nil && engineBinding != nil),let raw=variant.executable else {
      completion(.failure(LauncherError.unavailable(loc("Il prototipo della finestra condivisa richiede un gioco macOS nativo."))));return
    }
    let explicitSurface = args.firstIndex(of: "--host-game-transport").map {
      args.indices.contains($0+1) && args[$0+1] == "surface"
    } ?? false
    if let executable = engineBinding?.engine ?? wineBinding?.loader {
      mountHostedGame(game: game, variant: variant, sessionID: sessionID, executable: executable,
        nativeWindows: false, remoteLayer: wineBinding?.windowSessions == true || !explicitSurface,
        wineRuntime: wineRuntime, wineBinding: wineBinding, engineBinding: engineBinding,
        frameUploadClient: frameUploadClient, frameUploadLease: frameUploadLease, completion: completion)
      return
    }

    // Checking a signed game can read the entire executable. Keep the launcher
    // responsive and recheck session ownership before creating any views.
    let profile = state.activeProfile
    Task { @MainActor [weak self] in
      let result = await Task.detached(priority: .userInitiated) {
        Result { () -> (URL, NativeGamePreflight, NativeWindowBridgeMode) in
          let entry = URL(fileURLWithPath: raw)
          let executable = try entry.pathExtension.lowercased() == "app" ? NativeBinaryProbe.applicationExecutable(entry) : entry
          let checked = try NativeGamePreflight.inspect(executable: executable, variant: variant)
          let cards = ExternalGPUMonitor.connectedHardware()
          let choice = NativeGPUChoice.load(profile: profile, gameID: game.id, devices: cards)
          let removable = choice == .apple ? [] : NativeMetalDevice.available(in: cards)
          let mode = try checked.mode(choice: choice, devices: cards, removable: removable, forceWindows: args.contains("--host-native-windows"),
                                      forceSurface: explicitSurface)
          return (executable, checked, mode)
        }
      }.value
      guard let self, self.state.activeProfile == profile, self.session.isPreparingPresentation(sessionID: sessionID)
      else { completion(.failure(CancellationError())); return }
      switch result {
      case .failure(let error): completion(.failure(error))
      case .success(let (executable, checked, mode)):
        self.mountHostedGame(game: game, variant: variant, sessionID: sessionID, executable: executable,
          nativeWindows: mode == .windows, remoteLayer: mode == .windows || mode == .metalLayer || mode.nativeMetalRegistryID != nil,
          nativeMetalRegistryID: mode.nativeMetalRegistryID,
          nativeGPU: mode == .externalMetal ? checked : nil, completion: completion)
      }
    }
  }

  @MainActor private func mountHostedGame(game: Game, variant: GameVariant, sessionID: UUID, executable: URL,
      nativeWindows: Bool, remoteLayer: Bool, nativeMetalRegistryID: UInt64? = nil,
      nativeGPU: NativeGamePreflight? = nil,
      wineRuntime: WineHostedRuntimeBinding? = nil, wineBinding: SessionWinePresentationBinding? = nil,
      engineBinding: SessionEnginePresentationBinding? = nil,
      frameUploadClient: ReadyIOSurfaceUploadClient? = nil,
      frameUploadLease: SessionLocalAppleExternalOutputLease? = nil,
      completion: @escaping (Result<SessionGamePresentation?, Error>) -> Void) {
    let args = CommandLine.arguments
    let sharedWindows = nativeWindows || wineBinding?.windowSessions == true
    do {
      try FileManager.default.createDirectory(at:paths.logs,withIntermediateDirectories:true,attributes:[.posixPermissions:0o700])
      let placement=hostedWindowPlacement ?? HostedWindowPlacement(window:window)
      hostedWindowPlacement=placement
      let identity=activeGameSession ?? ReadyGameSessionIdentity(generation:sessionID,gameID:game.id,profile:state.activeProfile)
      if activeGameSession==nil{activeGameSession=identity}
      if sharedWindows,launchSplash==nil{showLaunchSplash(game:game,variant:variant,launchID:sessionID)}
      let controller=HostedGamePresentationController(window:window,canvas:canvas,placement:placement,
        onFailure:{[weak self]error in guard let self,self.activeGameSession==identity,!self.gameCloseActive else{return};self.showLaunchFailure(error,gameID:game.id);self.session?.quit(origin:.presentationFailure)},
        onQuit:{[weak self]in guard let self,self.activeGameSession==identity else{return};_=self.requestGameClose(gameID:game.id)},
        onShowInterface:{[weak self]in guard let self,self.activeGameSession==identity else{return};self.beginGameInterface(gameID:game.id)},
        onHideInterface:{[weak self]in guard let self,self.activeGameSession==identity else{return};self.endGameInterface()},
        onInterfaceMove:{[weak self]delta in guard let self,self.activeGameSession==identity else{return};self.moveGameInterfaceSelection(delta)},
        onInterfaceConfirm:{[weak self]in guard let self,self.activeGameSession==identity else{return};self.activateGameInterfaceSelection()},
        liveGPUBlur:!sharedWindows && wineBinding==nil && engineBinding==nil && args.contains("--host-game-gpu-blur"),cardControllerGate:wineWindowCardInputGate,preserveInterfaceOnStop:{[weak self]in self?.gameCloseState?.identity==identity && self?.gameCloseState?.preservesInterface==true})
      hostedPresentation=controller
      controller.displaysLocalShell = { [weak self] in self?.gameLibraryIsOnMonitor != true }
      controller.returnFromWebApp = { [weak self] in self?.returnFromWebAppInGameInterface() ?? false }
      controller.onForeground = { [weak self] in
        guard let self, self.activeGameSession == identity else { return }
        self.commitGameLaunchToForeground()
        self.scheduleLinuxMeasurementEnd(identity.generation)
        self.finishLaunchSplash()
      }
      controller.onLaunchCoverRetired = { [weak self] in
        guard self?.activeGameSession == identity else { return }
        self?.retireGameLaunchCover()
      }
      controller.onWineWindowsChanged={[weak self]in
        guard let self,self.activeGameSession==identity,self.gameInterfaceVisible,let page=self.gameSessionPage,self.pages.isDisplayingContent(page)else{return}
        page.updateWindows(self.hostedPresentation?.wineWindows ?? []);self.pages.layoutCurrentNow()
      }
      let shim:URL
      if nativeWindows{shim=project.appendingPathComponent("Build/libReadyNativeWindows.dylib")}
      else if let engineBinding{shim=engineBinding.bridge}
      else if let wineRuntime{shim=wineRuntime.bridge.url}
      else if let target = args.firstIndex(of: "--host-game-view"), args.indices.contains(target+1),
              args[target+1] == game.storeID, let index=args.firstIndex(of:"--host-game-shim"),args.indices.contains(index+1),args[index+1].hasPrefix("/") {
        shim=URL(fileURLWithPath:args[index+1])
      }else{shim=project.appendingPathComponent("Build/libReadyHostedGame.dylib")}
      controller.prepare(executable:executable,shim:shim,
        diagnostics:paths.logs.appendingPathComponent("hosted-game-"+sessionID.uuidString.lowercased()+".jsonl"),
        // Native HUD opt-in does not implicitly instrument Wine. The observed
        // Buckshot first-present stall includes HUD font setup on Wine's Metal
        // completion queue; a separate explicit opt-in keeps that experiment scoped.
        // OpenGL has no Metal game HUD to show. Avoid instrumenting a native
        // launcher's unrelated WebKit/media Metal queues with the global opt-in.
        metalHUD:!nativeWindows && args.contains(wineBinding == nil && engineBinding == nil ? "--metal-hud":"--wine-metal-hud"),exclusive:args.contains("--exclusive-hosted-view"),
        remoteLayer: remoteLayer,
        wineBinding:wineBinding,nativeWindows:nativeWindows,engineBinding:engineBinding,
        frameUploadClient:frameUploadClient,frameUploadLease:frameUploadLease,
        metricsRecording:self.state.isMetricsRecordingActive, externalMetal: nativeGPU != nil,
        nativeMetalRegistryID: nativeMetalRegistryID) { result in
          completion(result.map { presentation in
            var lease = presentation
            lease?.nativeGPU = nativeGPU
            lease?.nativeMetalRegistryID = nativeMetalRegistryID
            if nativeGPU != nil {
              lease?.observeNativeWindow = { [weak controller] telemetry in
                MainActor.assumeIsolated { controller?.observeNativeWindow(telemetry) }
              }
              lease?.enableNativePyrowave = { [weak controller] in
                MainActor.assumeIsolated { controller?.enableNativePyrowave() ?? false }
              }
              lease?.enableNativeDisplay = { [weak controller] registryID in
                MainActor.assumeIsolated { controller?.enableNativeDisplay(registryID) ?? false }
              }
            }
            return lease
          })
        }
    }catch{completion(.failure(error))}
  }
}
