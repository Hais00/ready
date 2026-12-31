// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// Profile-owned services, separate from disposable game capabilities. The
/// existing account broker remains the only interactive authentication flow.
@MainActor final class ResidentSteamServices {
  private weak var app:AppDelegate?
  private var epoch=UUID(),nativeEpoch=UUID()
  private var activePlatform:GamePlatform?
  private var account=""
  private var networkGeneration:UUID?
  private var native:SteamNativeGameSession?
  private weak var personaNative:SteamNativeGameSession?
  private var nativePersonaValue:UInt32?
  private var nativeLease:PrefixLease?
  private var windows:ReadyResidentWindowsEnvironment?
  private var warmer:SessionManager?
  private var nativeStarting=false,windowsStarting=false
  private var nativeReaping=false,nativeIdleRetired=false
  private let nativeReapBarrier=DispatchGroup()
  private var nativeWaiters=[(Result<SteamNativeGameSession,Error>)->Void]()
  private var windowsWaiters=[(Result<ReadyResidentWindowsEnvironment,Error>)->Void]()
  private var grants=[UUID:SteamGameAuthorization]()
  private var pendingNativeGames=[UUID:SteamNativeGameSession]()
  private var startupAttempted=Set<GamePlatform>()
  private var resetting=false
  private var windowsSuspended=false,windowsEpoch=UUID()
  private var resetWaiters=[()->Void]()
  init(app:AppDelegate){self.app=app;record(.macOS,"idle");record(.windows,"idle")}
  func updateNativePresence(_ value:UInt32?) {
    guard let value,let app,let network=app.steamNetwork,network.state.online,
      network.state.steamID==account,!resetting else{return}
    guard let native else{return}
    if personaNative===native,nativePersonaValue==value{return}
    personaNative=native;nativePersonaValue=value;native.setPersonaState(value)
  }

  func observeAccount() {
    guard let app,!app.maintenanceInProgress,let network=app.steamNetwork,app.steamAccountReady(network) else{return}
    if !account.isEmpty,account != network.state.steamID { reset{[weak self]in self?.observeAccount()};return }
    account=network.state.steamID
    if networkGeneration != network.generation {networkGeneration=network.generation;startupAttempted.removeAll()}
    guard !resetting else{return}
    let platforms: [GamePlatform] = app.activeRuntime().isInProcessEngine ? [.macOS] : [.macOS, .windows]
    for platform in platforms where (activePlatform==nil || activePlatform==platform) && !startupAttempted.contains(platform) && (platform != .windows || !windowsSuspended) && (platform != .macOS || !nativeIdleRetired) {
      let candidates=app.state.games.filter{$0.store == .steam && ($0.profileIDs==nil || $0.profileIDs!.contains(app.state.activeProfile))}
        .map{app.state.configured($0)}.sorted{($0.lastPlayed ?? .distantPast)>($1.lastPlayed ?? .distantPast)}
      guard let choice=candidates.compactMap({game->(Game,GameVariant)? in
        guard let variant=game.variants.first(where:{$0.platform==platform && $0.installed && $0.executable != nil})else{return nil}
        return(game,variant)
      }).first else{continue}
      startupAttempted.insert(platform)
      if platform == .macOS {ensureNative(choice.0,variant:choice.1){_ in}}
      else{ensureWindows(choice.0,variant:choice.1){_ in}}
    }
  }
  func resumeAfterGame(retireNative:Bool=false) {
    if retireNative{retireNativeAfterGame()}
    windowsSuspended=false
    if windows?.isReady != true{startupAttempted.remove(.windows)}
    if native?.isReady != true,!nativeIdleRetired{startupAttempted.remove(.macOS)}
    observeAccount()
  }
  private func retireNativeAfterGame(){
    guard app?.session.running != true else{return}
    nativeIdleRetired=true;startupAttempted.insert(.macOS)
    guard let previous=native,!nativeReaping else{return}
    let retainedLease=nativeLease,generation=epoch,retiredPID=previous.residentProcessID
    native=nil;nativeLease=nil;nativeEpoch=UUID();previous.onInvalidated=nil
    nativeReaping=true;nativeReapBarrier.enter();record(.macOS,"draining")
    // A borrowed game's stop leaves the account worker alive. Release its
    // genuine SDK user/pipe too, after the game keeper has exited. A later
    // manual Play waits for reap and restores this worker from cached login.
    previous.stop{[self]in
      withExtendedLifetime(retainedLease){}
      nativeReaping=false
      if epoch==generation{record(.macOS,"standby",stoppedBackendPID:retiredPID)}
      nativeReapBarrier.leave()
    }
  }
  func pauseWindowsForLegacyGame(completion:@escaping()->Void) {
    windowsSuspended=true;windowsEpoch=UUID();startupAttempted.insert(.windows)
    let pending=warmer,previous=windows;warmer=nil;windows=nil;windowsStarting=false
    let waiters=windowsWaiters;windowsWaiters.removeAll();waiters.forEach{$0(.failure(SteamWineSessionPreparation.Failure.cancelled))}
    pending?.quit()
    let group=DispatchGroup()
    if let previous{group.enter();previous.stop{group.leave()}}
    if let pending,pending.running {
      group.enter();func wait(){if pending.running{DispatchQueue.main.asyncAfter(deadline:.now()+0.05){wait()}}else{group.leave()}};wait()
    }
    group.notify(queue:.main,execute:completion)
  }
  private func grant(game:Game,completion:@escaping(Result<SteamGameAuthorizationGrant,Error>)->Void) {
    guard let app,let network=app.steamNetwork,app.steamAccountReady(network),network.profile==app.state.activeProfile else {
      completion(.failure(SteamGameAuthorization.Failure.unavailable));return
    }
    let generation=epoch,id=UUID(),profile=network.profile
    let authorization=SteamGameAuthorization(network:network,credentialAccess:.persistent(stateRoot:app.paths.root))
    grants[id]=authorization
    authorization.prepare(profile:profile,gameID:game.storeID){[weak self] result in
      guard let self,self.epoch==generation,self.grants.removeValue(forKey:id) != nil else{return}
      completion(result.mapError{$0 as Error})
    }
  }
  private func record(_ platform:GamePlatform,_ state:String,stoppedBackendPID:Int32?=nil) {
    guard let app else{return}
    var facts:[String:Any]=["schema":1,"platform":platform.rawValue,"state":state,"resident":true,"generation":epoch.uuidString,"ownerPID":ProcessInfo.processInfo.processIdentifier,
      "uptimeMilliseconds":DispatchTime.now().uptimeNanoseconds/1_000_000]
    if platform == .macOS,let pid=native?.residentProcessID{facts["backendPID"]=pid}
    if platform == .windows,let pid=(windows?.backend as?SteamWineGameSession)?.residentProcessID{facts["backendPID"]=pid}
    if let stoppedBackendPID{facts["stoppedBackendPID"]=stoppedBackendPID;facts["hostReaped"]=true}
    if let data=try?JSONSerialization.data(withJSONObject:facts,options:[.sortedKeys]) {
      try?AtomicFile.writePrivate(data,to:app.paths.logs.appendingPathComponent("resident-steam-"+platform.rawValue+".json"))
    }
  }
  func ensureNative(_ game:Game,variant:GameVariant,completion:@escaping(Result<SteamNativeGameSession,Error>)->Void) {
    if resetting {resetWaiters.append{[weak self]in self?.ensureNative(game,variant:variant,completion:completion)};return}
    if nativeReaping {
      let generation=epoch
      nativeReapBarrier.notify(queue:.main){[weak self]in
        guard let self,self.epoch==generation else{completion(.failure(SteamWineSessionPreparation.Failure.cancelled));return}
        self.ensureNative(game,variant:variant,completion:completion)
      };return
    }
    if let native,native.isReady {completion(.success(native));return}
    nativeWaiters.append(completion)
    guard !nativeStarting,let app else{return};nativeStarting=true
    let generation=epoch,nativeGeneration=nativeEpoch,profile=app.state.activeProfile,runtimeRoot=app.runtimeRoot,stateRoot=app.paths.root
    let templates=nativeTemplateIDs(app)
    record(.macOS,"preparing")
    Task { @MainActor [weak self]in
      let selection=await Task.detached(priority:.userInitiated){Result{try SteamNativeHostSelection.load(runtimeRoot:runtimeRoot,gameID:game.storeID,variant:variant,fallbackGameIDs:templates,stateRoot:stateRoot)}}.value
      guard let self,self.epoch==generation,self.nativeEpoch==nativeGeneration,let app=self.app,app.state.activeProfile==profile else{return}
      switch selection {
      case .failure(let error):self.finishNative(.failure(error))
      case .success(let binding):
        do {self.nativeLease=try PrefixLease(paths:app.paths,profile:profile,gameID:"ready-steam-native-service",usesWine:false)}
        catch {self.finishNative(.failure(error));return}
        self.grant(game:game){[weak self]result in
          guard let self,self.epoch==generation,self.nativeEpoch==nativeGeneration else{return}
          guard case .success(let grant)=result else{self.finishNative(.failure(SteamGameAuthorization.Failure.unavailable));return}
          do {
            let root=try SteamNativeStateDirectory.prepare(paths:app.paths,profile:profile,gameID:grant.gameID)
            self.native=try SteamNativeGameSession.start(binding:binding,grant:grant,game:game,variant:variant,profileStateRoot:root,serviceLease:self.nativeLease,personaState:app.readySocial?.sdkPersonaState){[weak self]result in
              guard let self,self.epoch==generation,self.nativeEpoch==nativeGeneration else{if case .success(let value)=result{value.stop()};return}
              self.finishNative(result.mapError{$0 as Error})
            }
          }catch{self.finishNative(.failure(error))}
        }
      }
    }
  }
  private func finishNative(_ result:Result<SteamNativeGameSession,Error>) {
    nativeStarting=false
    switch result {
    case .success(let service):
      native=service;record(.macOS,"ready")
      service.onInvalidated={[weak self,weak service]in
        guard let self,let service,self.native===service else{return}
        self.native=nil;service.stop{[weak self]in self?.nativeLease=nil};self.record(.macOS,"disconnected")
      }
    case .failure:
      let previous=native;native=nil
      if let previous{previous.stop{[weak self]in self?.nativeLease=nil}}else{nativeLease=nil}
      record(.macOS,"unavailable")
    }
    let waiters=nativeWaiters;nativeWaiters.removeAll();for waiter in waiters{waiter(result)}
  }
  func nativeGame(_ game:Game,variant:GameVariant,completion:@escaping(Result<SteamNativeGameSession,Error>)->Void) {
    guard app?.session.running != true else{completion(.failure(LauncherError.busy));return}
    nativeIdleRetired=false
    activePlatform = .macOS
    if windowsStarting {
      pauseWindowsForLegacyGame{[weak self]in self?.nativeGame(game,variant:variant,completion:completion)};return
    }
    if let backend=windows?.backend as?SteamWineGameSession {
      backend.parkForOtherPlatform{[weak self]result in
        if case .failure(let error)=result{completion(.failure(error));return}
        self?.prepareNativeGame(game,variant:variant,completion:completion)
      };return
    }
    prepareNativeGame(game,variant:variant,completion:completion)
  }
  private func prepareNativeGame(_ game:Game,variant:GameVariant,completion:@escaping(Result<SteamNativeGameSession,Error>)->Void) {
    ensureNative(game,variant:variant){[weak self]result in
      guard let self,let app=self.app else{return}
      guard case .success(let service)=result else{completion(result);return}
      let generation=self.epoch,runtime=app.runtimeRoot,root=app.paths.root,templates=self.nativeTemplateIDs(app)
      Task { @MainActor [weak self]in
        let selected=await Task.detached(priority:.userInitiated){Result{try SteamNativeHostSelection.load(runtimeRoot:runtime,gameID:game.storeID,variant:variant,fallbackGameIDs:templates,stateRoot:root)}}.value
        guard let self,self.epoch==generation else{return}
        guard case .success(let binding)=selected else{completion(.failure(SteamNativeGameSession.Failure.invalidSDK));return}
        self.grant(game:game){grant in
          guard case .success(let authorization)=grant else{completion(.failure(SteamNativeGameSession.Failure.grantUnavailable));return}
          do {
            let id=UUID()
            self.pendingNativeGames[id]=try SteamNativeGameSession.borrow(backend:service,binding:binding,grant:authorization,game:game,variant:variant){[weak self] result in
              self?.pendingNativeGames.removeValue(forKey:id);completion(result.mapError{$0 as Error})
            }
          }
          catch {completion(.failure(error))}
        }
      }
    }
  }
  private func nativeTemplateIDs(_ app:AppDelegate)->[String] {
    app.state.games.filter{$0.store == .steam && ($0.profileIDs==nil || $0.profileIDs!.contains(app.state.activeProfile))}
      .map(\.storeID)
  }
  private func readRoots(_ app:AppDelegate)->[URL] {
    var roots=Set<String>()
    let home=FileManager.default.homeDirectoryForCurrentUser
    let protected=[app.paths.root.appendingPathComponent("Profiles"),home.appendingPathComponent("Library/Keychains"),
      home.appendingPathComponent("Library/Application Support/M1Launcher"),home.appendingPathComponent(".ssh")].map{$0.resolvingSymlinksInPath().path}
    for library in (try?app.storageLibraries.list()) ?? [] where [.online,.readOnly].contains(library.availability) {
      let root=URL(fileURLWithPath:library.library.rootPath).resolvingSymlinksInPath().path
      if !protected.contains(where:{$0==root || $0.hasPrefix(root+"/") || root.hasPrefix($0+"/")}),
        (try?SteamWineHostBinding.directory(URL(fileURLWithPath:root),privateOnly:false)) != nil {roots.insert(root)}
    }
    for game in app.state.games where game.store == .steam && (game.profileIDs==nil || game.profileIDs!.contains(app.state.activeProfile)) {
      for variant in app.state.configured(game).variants where variant.platform == .windows && variant.installed {
        if let root=try?variant.installationDirectory(){roots.insert(root.resolvingSymlinksInPath().path)}
      }
    }
    return roots.sorted().map{URL(fileURLWithPath:$0)}
  }
  func ensureWindows(_ game:Game,variant:GameVariant,completion:@escaping(Result<ReadyResidentWindowsEnvironment,Error>)->Void) {
    if resetting{resetWaiters.append{[weak self]in self?.ensureWindows(game,variant:variant,completion:completion)};return}
    guard let app else{completion(.failure(SteamWineSessionPreparation.Failure.cancelled));return}
    guard !app.activeRuntime().isInProcessEngine else {
      completion(.failure(LauncherError.unavailable(
        loc("I giochi Windows di Steam richiedono ancora l’integrazione con il nuovo motore."))))
      return
    }
    if let windows,let backend=windows.backend as?SteamWineGameSession,backend.isResidentAlive {
      do {
        let plan=try LaunchPlan.build(game:game,variant:variant,runtime:app.activeRuntime(),paths:app.paths,
          profile:app.state.activeProfile,overlay:nil,controlURL:app.paths.root.appendingPathComponent("resident-plan-only.json"))
        let presentationRoots=(try app.session.validateWinePresentation?(variant,app.activeRuntime(),plan) ?? [])
          + [app.paths.root.appendingPathComponent("Components/SessionTools").resolvingSymlinksInPath()]
        if windows.matchesConfiguration(plan,runtime:app.activeRuntime()),backend.canServe(variant:variant,presentationReadRoots:presentationRoots) {
          backend.awaitConnection{result in completion(result.map{windows})};return
        }
      }catch{completion(.failure(error));return}
      guard !app.session.running else{completion(.failure(LauncherError.busy));return}
      self.windows=nil;windows.stop{[weak self]in self?.ensureWindows(game,variant:variant,completion:completion)};return
    }
    windowsWaiters.append(completion)
    guard !windowsStarting else{return};windowsStarting=true
    let generation=epoch,windowGeneration=windowsEpoch,profile=app.state.activeProfile,root=app.paths.root,roots=readRoots(app)
    let runtime=app.activeRuntime(),paths=app.paths,project=app.project
    let configuration=FrontendSupportPaths.configuration(paths:paths,runtimeRoot:app.runtimeRoot)
    record(.windows,"preparing")
    Task { @MainActor [weak self]in
      let selected=await Task.detached(priority:.userInitiated){Result{()->SteamWineHostBinding in
        let selection=try SteamWineGameSelection.inspect(game:game,variant:variant,profile:profile)
        let plan=try LaunchPlan.build(game:game,variant:variant,runtime:runtime,paths:paths,profile:profile,
          overlay:nil,controlURL:root.appendingPathComponent("resident-plan-only.json"))
        guard let engine=plan.engine,let server=runtime.engineWineServers?[engine.rawValue] ?? runtime.wineServer else {
          throw LauncherError.unavailable(loc("Ambiente Wine Steam incompleto."))
        }
        let binding=try SteamWineHostBinding.loadForLaunch(stateRoot:root,project:project,configuration:configuration,
          architecture:selection.architecture,wine:try runtime.selectedWineLoader(engine:engine),wineserver:URL(fileURLWithPath:server))
        guard binding.supportsDistinctLogonInstance,binding.supportsResidentReactivation,binding.supportsCachedLoginCandidate else{throw LauncherError.unavailable(loc("Aggiorna il componente Steam Windows prima di usare i servizi residenti condivisi."))}
        return binding
      }}.value
      guard let self,self.epoch==generation,self.windowsEpoch==windowGeneration,!self.windowsSuspended,let app=self.app,app.state.activeProfile==profile else{return}
      let binding:SteamWineHostBinding
      switch selected {
      case .success(let value): binding=value
      case .failure(let error): self.finishWindows(.failure(error));return
      }
      let preparation=SteamWineSessionPreparation(binding:binding,game:game,variant:variant,profile:profile,stateRoot:root,
        cachedLoginCandidate:true,serviceOnly:true,gameReadRoots:roots,freshGrant:{[weak self]callback in self?.grant(game:game,completion:callback)})
      let diagnostics=SteamWinePreparationDiagnostics(root:root);preparation.onDiagnostic={diagnostics?.record($0)}
      let manager=SessionManager(paths:app.paths,project:app.project,runtimeRoot:app.runtimeRoot)
      // Account readiness does not depend on an installed UI hosting component.
      // Actual Play keeps the strict validator. Installing/replacing a component
      // later requires a controlled restart if its code roots were not granted.
      let inspectPresentation=app.session.validateWinePresentation
      manager.validateWinePresentation={variant,runtime,plan in (try?inspectPresentation?(variant,runtime,plan)) ?? []}
      self.warmer=manager
      manager.start(game:game,variant:variant,profile:profile,winePreparation:preparation,prewarm:{[weak self]result in
        guard let self,self.epoch==generation,self.windowsEpoch==windowGeneration else{if case .success(let value)=result{value.stop()};return}
        self.finishWindows(result)
      }){_ in}
    }
  }
  private func finishWindows(_ result:Result<ReadyResidentWindowsEnvironment,Error>) {
    windowsStarting=false;warmer=nil
    switch result {
    case .success(let environment):
      windows=environment;record(.windows,"ready")
      (environment.backend as?SteamWineGameSession)?.onConnectionChanged={[weak self,weak environment] connected in
        guard let self,let environment,self.windows===environment else{return}
        self.record(.windows,connected ? "ready":"reconnecting")
      }
      environment.backend.onInvalidated={[weak self,weak environment]in
        guard let self,let environment,self.windows===environment else{return}
        self.windows=nil;environment.stop();self.record(.windows,"disconnected")
      }
    case .failure:record(.windows,"unavailable")
    }
    let waiters=windowsWaiters;windowsWaiters.removeAll();for waiter in waiters{waiter(result)}
  }
  private func prepareInProcessWindowsGame(
    _ game: Game, variant: GameVariant, app: AppDelegate, runtime: RuntimeConfiguration,
    completion: @escaping (Result<SteamWineSessionPreparation, Error>) -> Void
  ) {
    let generation = epoch, profile = app.state.activeProfile
    let paths = app.paths, project = app.project
    let configuration = FrontendSupportPaths.configuration(paths: paths, runtimeRoot: app.runtimeRoot)
    Task { @MainActor [weak self] in
      let result = await Task.detached(priority: .userInitiated) {
        Result {
          let selection = try SteamWineGameSelection.inspect(game: game, variant: variant, profile: profile)
          guard let server = runtime.wineServer else {
            throw LauncherError.invalid(loc("Wineserver Steam non disponibile."))
          }
          return try SteamWineHostBinding.loadForLaunch(
            stateRoot: paths.root, project: project, configuration: configuration,
            architecture: selection.architecture, wine: runtime.selectedBaseWineLoader(),
            wineserver: URL(fileURLWithPath: server))
        }
      }.value
      guard let self, self.epoch == generation, self.app?.state.activeProfile == profile,
        self.app?.activeRuntime().runtimeIdentity == runtime.runtimeIdentity
      else { completion(.failure(SteamWineSessionPreparation.Failure.cancelled)); return }
      completion(result.map { binding in
        SteamWineSessionPreparation(
          binding: binding, game: game, variant: variant, profile: profile, stateRoot: paths.root,
          cachedLoginCandidate: binding.supportsCachedLoginCandidate,
          freshGrant: { [weak self] callback in self?.grant(game: game, completion: callback) })
      })
    }
  }

  func windowsGame(_ game:Game,variant:GameVariant,
                   completion:@escaping(Result<SteamWineSessionPreparation,Error>)->Void) {
    guard app?.session.running != true else{completion(.failure(LauncherError.busy));return}
    if nativeReaping {
      let generation=epoch
      nativeReapBarrier.notify(queue:.main){[weak self]in
        guard let self,self.epoch==generation else{completion(.failure(SteamWineSessionPreparation.Failure.cancelled));return}
        self.windowsGame(game,variant:variant,completion:completion)
      };return
    }
    activePlatform = .windows;windowsSuspended=false
    // A native client must not reassert its playing session during Windows
    // activation. Cancel only the idle platform service, never a running game.
    nativeEpoch=UUID();nativeStarting=false
    let previous=native,retainedLease=nativeLease;native=nil;nativeLease=nil
    let waiters=nativeWaiters;nativeWaiters.removeAll();waiters.forEach{$0(.failure(SteamWineSessionPreparation.Failure.cancelled))}
    if let previous {
      previous.stop{[weak self]in
        withExtendedLifetime(retainedLease){}
        self?.record(.macOS,"standby");self?.windowsGame(game,variant:variant,completion:completion)
      };return
    }
    if let app {
      let runtime = app.activeRuntime()
      if runtime.isInProcessEngine {
        // Keep the worker bound to this Play session. The game's ReadyEngine
        // process owns presentation and the GPU independently of Steam.
        pauseWindowsForLegacyGame { [weak self, weak app] in
          guard let self, let app else {
            completion(.failure(SteamWineSessionPreparation.Failure.cancelled))
            return
          }
          self.prepareInProcessWindowsGame(game, variant: variant, app: app, runtime: runtime,
                                           completion: completion)
        }
        return
      }
    }
    ensureWindows(game,variant:variant){[weak self]result in
      guard let self,let app=self.app else{return}
      let environment:ReadyResidentWindowsEnvironment
      switch result {
      case .success(let value): environment=value
      case .failure(let error): completion(.failure(error));return
      }
      guard let backend=environment.backend as?SteamWineGameSession else{completion(.failure(SteamWineSessionPreparation.Failure.invalidContext));return}
      let preparation=SteamWineSessionPreparation(binding:backend.residentBinding,game:game,variant:variant,
        profile:app.state.activeProfile,stateRoot:app.paths.root,cachedLoginCandidate:true,
        residentEnvironment:environment,freshGrant:{[weak self]callback in self?.grant(game:game,completion:callback)})
      completion(.success(preparation))
    }
  }
  func reset(completion:@escaping()->Void = {}) {
    if resetting{resetWaiters.append(completion);return}
    resetting=true;epoch=UUID();nativeEpoch=UUID();activePlatform=nil;account="";startupAttempted.removeAll();nativeIdleRetired=false
    for value in grants.values{value.cancel()};grants.removeAll()
    for value in pendingNativeGames.values{value.stop()};pendingNativeGames.removeAll()
    let cancelled=SteamWineSessionPreparation.Failure.cancelled
    let n=nativeWaiters,w=windowsWaiters;nativeWaiters.removeAll();windowsWaiters.removeAll()
    n.forEach{$0(.failure(cancelled))};w.forEach{$0(.failure(cancelled))}
    warmer?.quit();let pending=warmer;warmer=nil
    let previousNative=native,previousWindows=windows;native=nil;windows=nil
    nativeStarting=false;windowsStarting=false
    let group=DispatchGroup()
    if nativeReaping{group.enter();nativeReapBarrier.notify(queue:.main){group.leave()}}
    if let previousNative{group.enter();previousNative.stop{group.leave()}}
    if let previousWindows{group.enter();previousWindows.stop{group.leave()}}
    if let pending,pending.running {
      group.enter()
      func wait(){if pending.running{DispatchQueue.main.asyncAfter(deadline:.now()+0.05){wait()}}else{group.leave()}}
      wait()
    }
    group.notify(queue:.main){[weak self]in
      MainActor.assumeIsolated{guard let self else{return};self.nativeLease=nil;self.resetting=false
        completion();let waiters=self.resetWaiters;self.resetWaiters.removeAll();waiters.forEach{$0()}}
    }
  }
}
