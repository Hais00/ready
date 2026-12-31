// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CoreFoundation
import Darwin
import LauncherCore

/// Owns one native guardian and one exact-prefix genuine Windows Steam worker.
/// No inherited launcher/DYLD environment; the game rendering shim is game-only.
final class SteamWineHostProcess: @unchecked Sendable {
  struct Context:Sendable {
    let prefix:URL;let wine:URL;let wineserver:URL;let sessionID:UUID;let nonce:String
    let personalDataRoots:[URL]
    let presentationReadRoots:[URL]
    let gameReadRoots:[URL]
    let sharedNamespace:String?
    let linux: LinuxSteamWineSession?
    let cachedLoginCandidate:Bool
    let cachedFreshCredential:Bool
    /// Empty when the engine of this session cannot read it.
    let controllerBus: String
    init(prefix:URL,wine:URL,wineserver:URL,sessionID:UUID,nonce:String,personalDataRoots:[URL]=[],presentationReadRoots:[URL]=[],gameReadRoots:[URL]=[],sharedNamespace:String?=nil,cachedLoginCandidate:Bool=false,cachedFreshCredential:Bool=false,linux: LinuxSteamWineSession? = nil,controllerBus: String = "") {
      self.controllerBus = controllerBus
      self.linux = linux
      self.prefix=prefix;self.wine=wine;self.wineserver=wineserver;self.sessionID=sessionID;self.nonce=nonce;self.personalDataRoots=personalDataRoots;self.presentationReadRoots=presentationReadRoots;self.cachedLoginCandidate=cachedLoginCandidate;self.cachedFreshCredential=cachedFreshCredential
      self.gameReadRoots=gameReadRoots;self.sharedNamespace=sharedNamespace
    }
    var namespace:String {sharedNamespace ?? "ReadyNative-"+sessionID.uuidString.replacingOccurrences(of:"-",with:"").lowercased()}
    var ipcParent:URL {URL(fileURLWithPath:"/private/tmp/.wine-\(getuid())",isDirectory:true)}
    var ipc:URL {
      var value=stat();_ = lstat(prefix.path,&value)
      return ipcParent.appendingPathComponent("server-\(String(UInt64(value.st_dev),radix:16))-\(String(value.st_ino,radix:16))")
    }
  }
  enum Failure:Error {case invalid,existingServer,system(Int32),unavailable}
  let context:Context
  let binding:SteamWineHostBinding
  let policyURL:URL
  private let queue=DispatchQueue(label:"ready.steam.wine.supervisor")
  private let reader=DispatchQueue(label:"ready.steam.wine.events")
  private let lock=NSLock()
  private var pid:pid_t = -1,life:Int32 = -1,health:Int32 = -1,gameLifetime:Int32 = -1
  private var reaped=false,readerDone=false,finished=false,stopping=false
  private var preparationComplete=false
  private var status:Int32=0,waiters=[()->Void]()
  var processID:Int32? {lock.lock();defer{lock.unlock()};return pid>0 && !finished ? pid:nil}
  private let onEvent:@MainActor([String:Any])->Void
  private let onExit:@MainActor()->Void
  private init(binding:SteamWineHostBinding,context:Context,policyURL:URL,
      onEvent:@escaping @MainActor([String:Any])->Void,onExit:@escaping @MainActor()->Void) {
    self.binding=binding;self.context=context;self.policyURL=policyURL;self.onEvent=onEvent;self.onExit=onExit
  }
  static func spawn(binding:SteamWineHostBinding,context:Context,selection:SteamWineGameSelection,packet:inout Data,prefixLease:FileHandle,
      onEvent:@escaping @MainActor([String:Any])->Void,onExit:@escaping @MainActor()->Void)throws->SteamWineHostProcess {
    defer{packet.resetBytes(in:0..<packet.count);packet.removeAll(keepingCapacity:false)}
    guard packet.count>=30,packet.count<=28+64+8192,packet.prefix(8)==Data("RDYAUTH1".utf8),
      context.wine==binding.path("wine"),context.wineserver==binding.path("wineserver")else{throw Failure.invalid}
    guard !context.cachedLoginCandidate || binding.supportsCachedLoginCandidate else{throw Failure.unavailable}
    try SteamWineHostBinding.directory(context.prefix)
    // The sandbox can create the server's private socket directory but not
    // the per-user Wine parent, which may be missing after a reboot.
    // Never adopt an existing server. A Linux session has its own LKD
    // /tmp and provider namespace from the preceding offline bootstrap.
    if let linux = context.linux {
      guard linux.matches(binding, selection), linux.prefix == context.prefix else { throw Failure.invalid }
      let temporary = linux.sockets.appendingPathComponent("tmp")
      var unreadable = false
      guard let entries = FileManager.default.enumerator(at: temporary, includingPropertiesForKeys: nil,
        options: [], errorHandler: { _, _ in unreadable = true; return false }) else { throw Failure.invalid }
      for case let file as URL in entries where file.lastPathComponent == "socket" {
        throw Failure.existingServer
      }
      guard !unreadable else { throw Failure.invalid }
    } else {
      let socket = context.ipc.appendingPathComponent("socket")
      let ipcParent = context.ipcParent
      if mkdir(ipcParent.path,0o700) != 0 && errno != EEXIST {throw Failure.system(errno)}
      try SteamWineHostBinding.wineIPCParent(ipcParent)
      var socketInfo=stat()
      if lstat(socket.path,&socketInfo)==0 {throw Failure.existingServer}
      guard errno==ENOENT else{throw Failure.invalid}
    }
    for root in context.personalDataRoots{try SteamWineHostBinding.directory(root)}
    try validatePresentationReadRoots(context.presentationReadRoots+context.gameReadRoots)
    // Stable, prefix-private writable Steam state; provider bytes stay central.
    // Some genuine SDKs use SteamPath-local provider lookup, so supply only
    // checked symbolic links. ActiveProcess still points to the pinned original.
    let clientState=context.prefix.appendingPathComponent("drive_c/ReadySteam")
    if mkdir(clientState.path,0o700) != 0 && errno != EEXIST {throw Failure.invalid}
    try SteamWineHostBinding.directory(clientState)
    let central=binding.path("client").deletingLastPathComponent()
    let names=binding.architecture == .x86_64 ? ["steamclient64.dll","tier0_s64.dll","vstdlib_s64.dll"]:["steamclient.dll","tier0_s.dll","vstdlib_s.dll"]
    for name in names {
      let source = context.linux == nil ? central.appendingPathComponent(name) :
        URL(fileURLWithPath: "/opt/ready-steam/client/" + name)
      let target = clientState.appendingPathComponent(name)
      if let existing=try? FileManager.default.destinationOfSymbolicLink(atPath:target.path) {
        guard existing==source.path else{throw Failure.invalid}
      }else{guard symlink(source.path,target.path)==0 else{throw Failure.invalid}}
    }
    let state=context.prefix.appendingPathComponent(".ready-steam-"+context.sessionID.uuidString.lowercased())
    guard mkdir(state.path,0o700)==0 else{throw Failure.invalid}
    for name in ["tmp","cache"] {guard mkdir(state.appendingPathComponent(name).path,0o700)==0 else{throw Failure.invalid}}
    let marker=context.prefix.appendingPathComponent(".ready-windows-auth-prefix")
    // Caller holds the only PrefixLease. Refuse to overwrite another guardian's
    // marker; teardown removes it only after exact-prefix wineserver wait.
    let markerFD=open(marker.path,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0o600)
    guard markerFD>=0 else{throw Failure.invalid}
    let nonce=Array(context.nonce.utf8);let n=nonce.withUnsafeBytes{Darwin.write(markerFD,$0.baseAddress,$0.count)};close(markerFD)
    guard n==nonce.count else{throw Failure.invalid}
    let policyURL=state.appendingPathComponent("host.sb")
    try AtomicFile.writePrivate(Data(policy(binding:binding,context:context,selection:selection,state:state).utf8),to:policyURL)
    let instance=SteamWineHostProcess(binding:binding,context:context,policyURL:policyURL,onEvent:onEvent,onExit:onExit)
    do {try instance.start(state:state,packet:&packet,prefixLease:prefixLease)}catch{try? FileManager.default.removeItem(at:marker);throw error}
    return instance
  }
  private func start(state:URL,packet:inout Data,prefixLease:FileHandle)throws {
    var descriptors=[Int32]()
    func pair()throws->(Int32,Int32) {
      var raw=[Int32](repeating:-1,count:2);guard pipe(&raw)==0 else{throw Failure.system(errno)}
      var moved=[Int32]()
      for source in raw {let fd=fcntl(source,F_DUPFD_CLOEXEC,10);close(source);guard fd>=0 else{for x in moved{close(x)};throw Failure.system(errno)};moved.append(fd)}
      descriptors+=moved;return(moved[0],moved[1])
    }
    var actions:posix_spawn_file_actions_t?,attr:posix_spawnattr_t?
    defer{for fd in descriptors{close(fd)};if actions != nil{posix_spawn_file_actions_destroy(&actions)};if attr != nil{posix_spawnattr_destroy(&attr)}}
    let input=try pair(),events=try pair(),lifetime=try pair(),presence=try pair()
    let gameBarrier = binding.usesInProcessEngine ? try pair() : nil
    var leaseInfo=stat();guard fstat(prefixLease.fileDescriptor,&leaseInfo)==0,leaseInfo.st_uid==getuid(),leaseInfo.st_mode&S_IFMT==S_IFREG else{throw Failure.invalid}
    let leaseFD=fcntl(prefixLease.fileDescriptor,F_DUPFD_CLOEXEC,10);guard leaseFD>=0 else{throw Failure.system(errno)};descriptors.append(leaseFD)
    _ = fcntl(input.1,F_SETNOSIGPIPE,1);_ = fcntl(lifetime.1,F_SETNOSIGPIPE,1)
    func check(_ code:Int32)throws {guard code==0 else{throw Failure.system(code)}}
    try check(posix_spawn_file_actions_init(&actions));try check(posix_spawnattr_init(&attr))
    try check(posix_spawn_file_actions_addchdir_np(&actions,state.path))
    for (source,target) in [(input.0,Int32(0)),(events.1,1),(lifetime.0,3),(presence.1,4),(leaseFD,5)] {try check(posix_spawn_file_actions_adddup2(&actions,source,target))}
    if let gameBarrier { try check(posix_spawn_file_actions_adddup2(&actions, gameBarrier.0, 6)) }
    try check(posix_spawn_file_actions_addopen(&actions,2,"/dev/null",O_WRONLY,0))
    for fd in descriptors{try check(posix_spawn_file_actions_addclose(&actions,fd))}
    try check(posix_spawnattr_setflags(&attr,Int16(POSIX_SPAWN_SETPGROUP|POSIX_SPAWN_SETSIGMASK|POSIX_SPAWN_SETSIGDEF|POSIX_SPAWN_CLOEXEC_DEFAULT)))
    try check(posix_spawnattr_setpgroup(&attr,0));var mask=sigset_t(),defaults=sigset_t();sigemptyset(&mask);sigemptyset(&defaults)
    for signal in [SIGPIPE,SIGTERM,SIGINT,SIGHUP]{sigaddset(&defaults,signal)}
    try check(posix_spawnattr_setsigmask(&attr,&mask));try check(posix_spawnattr_setsigdefault(&attr,&defaults))
    let tag=context.namespace.replacingOccurrences(of:"ReadyNative-",with:"")
    guard tag.count==32,let first=UInt8(tag.prefix(2),radix:16),let second=UInt8(tag.dropFirst(2).prefix(2),radix:16)else{throw Failure.invalid}
    let instanceIP="10.253.\(1+Int(first)%254).\(1+Int(second)%254)"
    // For Linux the same signed executable dispatches the worker and the
    // guardian's exact-prefix -k/-w commands to the pinned Linux Wine.
    let server = context.linux == nil ? context.wineserver : context.wine
    var args = ["/usr/bin/sandbox-exec", "-f", policyURL.path, binding.path("guardian").path,
                context.prefix.path, server.path, context.wine.path]
    if context.linux != nil {
      args += ["--ready-linux-store", "--native-online-host"]
    } else {
      args += binding.wineWorkerArguments
      args += ["--native-online-host", SteamWineHostBinding.windows(binding.path("client").deletingLastPathComponent())]
    }
    if binding.supportsDistinctLogonInstance{args += ["-private_ip_override",instanceIP]}
    var env=Self.environment(binding:binding,context:context,state:state)
    env["READY_WINDOWS_GUARDIAN_FD"]="3";env["READY_WINDOWS_PREFIX_NONCE"]=context.nonce
    if gameBarrier != nil { env["READY_WINDOWS_GAME_LIFETIME_FD"] = "6" }
    var argv=args.map{strdup($0)}+[nil]
    let environmentStrings=env.keys.sorted().map{key in key+"="+env[key]!}
    var envp=environmentStrings.map{strdup($0)}+[nil]
    defer{for x in argv{free(x)};for x in envp{free(x)}}
    try check(posix_spawn(&pid,"/usr/bin/sandbox-exec",&actions,&attr,&argv,&envp))
    life=lifetime.1;health=presence.0;gameLifetime=gameBarrier?.1 ?? -1
    descriptors.removeAll(where:{$0==life||$0==health||$0==gameLifetime||$0==events.0||$0==input.1})
    let readFD=events.0
    reader.async{self.readEvents(readFD)};queue.async{self.pollChild()}
    var owned=packet.withUnsafeBytes{Data(bytes:$0.baseAddress!,count:$0.count)}
    DispatchQueue(label:"ready.steam.wine.credential").async{
      defer{owned.resetBytes(in:0..<owned.count);owned.removeAll(keepingCapacity:false);close(input.1)}
      let ok=owned.withUnsafeBytes{raw->Bool in var offset=0;while offset<raw.count {let n=Darwin.write(input.1,raw.baseAddress!.advanced(by:offset),raw.count-offset);if n<0&&errno==EINTR{continue};if n<=0{return false};offset+=n};return true}
      if !ok{self.stop()}
    }
    queue.asyncAfter(deadline:.now()+180){if !self.reaped && !self.preparationComplete{DispatchQueue.main.async{self.onEvent(["stage":"preparation_deadline"])} }}
  }
  func completePreparation(){queue.async{self.preparationComplete=true}}
  /// In-process synchronization (Wine's inproc sync on shared memory, "msync") for engine sessions.
  /// On by default (verified on the Vega 64 and the RTX 2080 Ti, clean exits); READY_WINE_MSYNC=0 on
  /// Ready turns it off.
  static var engineMSync:String {ProcessInfo.processInfo.environment["READY_WINE_MSYNC"]=="0" ? "0":"1"}
  static func environment(binding:SteamWineHostBinding,context:Context,state:URL)->[String:String] {
    var env=["PATH":"/usr/bin:/bin","LANG":"C","LC_ALL":"C","HOME":context.prefix.path,"WINEPREFIX":context.prefix.path,"WINEDEBUG":"-all",
      "WINEDLLOVERRIDES":"mscoree=b;mshtml=d;steamclient,steamclient64=n","TMPDIR":state.appendingPathComponent("tmp").path+"/","XDG_CACHE_HOME":state.appendingPathComponent("cache").path,
      "steam_master_ipc_name_override":context.namespace,"READY_STEAM_WINE_BOUNDARY":"session-seatbelt-v2","READY_STEAM_WINE_PREFIX_NONCE":context.nonce]
    if binding.usesInProcessEngine {
      env["READY_WINE_GPU"] = "0"
      env["READY_WINE_BACKGROUND"] = "1"
      env["READY_WINE_SCREEN"] = "off"
      env["READY_GRAPHICS_LIBRARIES"] = "0"
      env["READY_APPLE_VULKAN"] = "0"
      // This backend shares the game's wineserver under its existing sandbox,
      // which deliberately denies named POSIX shared memory: the server then
      // keeps the in-process synchronization state in an unlinked file.
      env["WINEMSYNC"] = engineMSync
      // This session starts the prefix's device services, which serve its games' controllers.
      env.merge(ControllerBus.environment(context.controllerBus)) { _, bus in bus }
    } else {
      let external=context.wine.deletingLastPathComponent().deletingLastPathComponent().appendingPathComponent("lib/external")
      let apple=FileManager.default.fileExists(atPath:external.appendingPathComponent("libd3dshared.dylib").path)
      let dependencies=(apple ? external.path+":" : "")+binding.vulkanRoot.path+":"+binding.dependencyRoot.appendingPathComponent("lib").path
      if apple {
        env["DYLD_FRAMEWORK_PATH"]=external.path
        env["CX_APPLEGPTK_LIBD3DSHARED_PATH"]=external.appendingPathComponent("libd3dshared.dylib").path
      }
      env["READY_WINDOWS_DEPENDENCY_PATH"]=dependencies
      env["P11_MODULE_PATH"]=binding.dependencyRoot.appendingPathComponent("lib/pkcs11").path
      env["P11_PACKAGE_CONFIG_MODULES"]=binding.dependencyRoot.appendingPathComponent("share/p11-kit/modules").path
      env["P11_SYSTEM_CONFIG_MODULES"]=binding.dependencyRoot.appendingPathComponent("etc/pkcs11/modules").path
    }
    if context.cachedLoginCandidate{
      env["READY_STEAM_WINE_LOGIN_POLICY"]="cached-first-candidate-v1"
      env["READY_STEAM_WINE_CREDENTIAL_MODE"]=context.cachedFreshCredential ? "fresh":"reuse"
    }
    if let linux = context.linux {
      env.merge(linux.environment(binding)) { _, scoped in scoped }
    }
    WineNetworkPolicyFile.shared.apply(to: &env)
    return env
  }
  static func validatePresentationReadRoots(_ roots:[URL])throws {
    for root in roots{try SteamWineHostBinding.directory(root,privateOnly:false)}
  }
  /// Internal for the account-free policy boundary control; does not spawn.
  static func policy(binding:SteamWineHostBinding,context:Context,selection:SteamWineGameSelection,state:URL)->String {
    if let linux = context.linux { return linux.policy(binding, offline: false) }
    func q(_ s:String)->String {String(decoding:try! JSONSerialization.data(withJSONObject:s,options:[.fragmentsAllowed,.withoutEscapingSlashes]),as:UTF8.self)}
    func paths(_ kind:String,_ paths:[URL])->String {paths.map{"(\(kind) \(q($0.path)))"}.joined(separator:" ")}
    // Same measured Seatbelt boundary as steam_windows_authenticated_host.py:
    // this is the shared Wine SESSION boundary, not per-worker isolation: the
    // server brokers NT file opens for game and SDK consumers too. Permit the
    // selected installation read-only and selected virtual-profile folders RW,
    // while denying real home/Keychain, other profiles and unrelated local IPC.
    var s="(version 1)\n(allow default)\n(deny network*)\n(deny appleevent-send)\n(allow mach-lookup (global-name \"com.apple.trustd.agent\"))\n"
    s+=SteamSandboxPolicy.kernelEventNotifications
    s+=SteamSandboxPolicy.steamDatagramReception
    s+=SteamSandboxPolicy.wineGameLoopback
    s+="(allow network-outbound (require-not (remote ip \"localhost:*\")))\n(deny network-outbound (remote unix-socket (path-regex #\".*\")))\n"
    s+="(allow network-outbound (remote unix-socket (path-literal \"/private/var/run/mDNSResponder\")) (remote unix-socket (path-literal \"/var/run/mDNSResponder\")))\n(allow network-bind)\n"
    let socket=q(context.ipc.appendingPathComponent("socket").path)
    s+="(allow network-bind network-inbound network-outbound (local unix-socket (path-literal \(socket))) (remote unix-socket (path-literal \(socket))))\n(deny ipc-posix-shm ipc-posix-sem)\n"
    s+="(deny file-read* "+["/Users","/Volumes","/private/var/root","/Library/Keychains","/private/var/folders","/private/tmp","/tmp","/opt/homebrew","/usr/local"].map{"(subpath \(q($0)))"}.joined(separator:" ")+")\n(allow file-read-metadata)\n"
    s+="(allow file-read* "+paths("subpath",binding.readRoots+[context.prefix,context.ipc,selection.installation]+context.personalDataRoots+context.presentationReadRoots+context.gameReadRoots)+" "+paths("literal",[selection.sdk,binding.path("guardian")])+" )\n"
    if let policy = WineNetworkPolicyFile.shared.url {
      s += "(allow file-read-data (literal \(q(policy.path))))\n"
    }
    s+="(deny file-write*)\n(allow file-write* "+paths("subpath",[context.prefix,context.ipc]+context.personalDataRoots)+" (literal \"/dev/null\"))\n"
    var executables = [context.wine, context.wineserver, binding.path("guardian")]
    if !binding.usesInProcessEngine {
      executables.append(context.wine.deletingLastPathComponent().deletingLastPathComponent()
        .appendingPathComponent("lib/wine/x86_64-unix/wine"))
    }
    // Wine's server opens a library before a process maps it, D3DMetal's too: only Apple's files are in that folder.
    if binding.usesInProcessEngine { s += "(allow file-read* (subpath \(q(D3DMetalToolkit.folder.path))))\n" }
    // The controller bus is the only shared memory: the pads of this session live there.
    if binding.usesInProcessEngine { s += ControllerBus.sandboxRules(context.controllerBus) }
    s+="(deny process-exec)\n(allow process-exec "+paths("literal",executables)+")\n"
    return s
  }
  private func readEvents(_ fd:Int32) {
    defer{close(fd);queue.async{self.readerDone=true;self.finish()}}
    var buffer=Data(),storage=[UInt8](repeating:0,count:4096),windowBytes=0
    var windowStarted=ProcessInfo.processInfo.systemUptime
    while true {
      let n=Darwin.read(fd,&storage,storage.count);if n<0&&errno==EINTR{continue};if n<=0{break}
      let now=ProcessInfo.processInfo.systemUptime
      if now-windowStarted>=10{windowStarted=now;windowBytes=0}
      buffer.append(contentsOf:storage.prefix(n));windowBytes+=n
      guard windowBytes<=2*1024*1024,buffer.count<=131072 else{stop();break}
      while let newline=buffer.firstIndex(of:10) {
        let data=Data(buffer[..<newline]);buffer.removeSubrange(...newline)
        guard data.count<=65536,let raw=try? JSONSerialization.jsonObject(with:data)as?[String:Any],let stage=raw["stage"]as?String,stage.count<=80 else{stop();return}
        // Only fixed status keys, booleans/numeric results. Never untrusted DLL
        // text, account/token bytes, exception text, PICS title or paths.
        var event:[String:Any] = ["stage":stage]
        for key in ["authenticated","reconnecting","ownershipTicketReceived","publicAppSubscribed","nativeLoggedOn","identityMatchesExpected","identityReturnGuards","callbackGuards","ownershipReceived","initialized","providerMatches","loggedOn","appMatches","matchedModules","accepted","privateRegistry","privateNamespace","credentialsRead","parentClosed","cleared","candidateOnly","cachedSelected","availableAndSelected","credentialSettersCalled","freshCredentialRevision","distinctLogonInstance"] {
          if let value=raw[key]as?NSNumber,CFGetTypeID(value)==CFBooleanGetTypeID(){event[key]=value.boolValue}
        }
        for key in ["ownershipResult","connectionResult","disconnectResult","hostPID","lifetimeStopReasonCode"] {if let n=raw[key]as?NSNumber,CFGetTypeID(n) != CFBooleanGetTypeID(){event[key]=n}}
        if let slot=raw["slot"]as?NSNumber,CFGetTypeID(slot) != CFBooleanGetTypeID(),slot.doubleValue.rounded()==slot.doubleValue,
          slot.intValue>=0,slot.intValue<=255{event["slot"]=slot.intValue}
        for(key,allowed)in ["phase":Set(["boundary","lifeline","status","credential","apartment","factory","native_action"]),"errorKind":Set(["io","abi","com","unsupported","other"])] {
          if let value=raw[key]as?String,allowed.contains(value){event[key]=value}
        }
        if let value=raw["nativeCode"]as?NSNumber,CFGetTypeID(value) != CFBooleanGetTypeID(),
          value.doubleValue.isFinite,value.doubleValue.rounded()==value.doubleValue,
          value.doubleValue>=Double(Int32.min),value.doubleValue<=Double(Int32.max){event["nativeCode"]=value.int64Value}
        DispatchQueue.main.async{self.onEvent(event)}
      }
    }
  }
  func takeGameHealthReadFD()throws->Int32 {lock.lock();defer{lock.unlock()};guard health>=0,!finished else{throw Failure.unavailable};let result=health;health = -1;return result}
  func duplicateGameHealthReadFD()throws->Int32 {
    lock.lock();defer{lock.unlock()}
    guard health>=0,!finished else{throw Failure.unavailable}
    let value=fcntl(health,F_DUPFD_CLOEXEC,10);guard value>=0 else{throw Failure.system(errno)};return value
  }
  func takeGameLifetimeWriteFD() throws -> Int32 {
    lock.lock(); defer { lock.unlock() }
    guard gameLifetime >= 0, !finished else { throw Failure.unavailable }
    let writer = gameLifetime
    gameLifetime = -1
    return writer
  }
  private func closeGameLifetime() {
    lock.lock(); defer { lock.unlock() }
    if gameLifetime >= 0 { close(gameLifetime); gameLifetime = -1 }
  }
  func stop(){stop(completion:{})}
  func stop(completion:@escaping()->Void) {
    queue.async{
      if self.finished {DispatchQueue.main.async(execute:completion);return};self.waiters.append(completion)
      guard !self.stopping else{return};self.stopping=true
      if self.life>=0{close(self.life);self.life = -1}
      self.closeGameLifetime()
      // The guardian owns exact-prefix cleanup and reaping. Do not SIGKILL it
      // before wineserver -w; an unverified cleanup must retain the prefix lock.
    }
  }
  private func pollChild() {
    guard !reaped else{return};var value:Int32=0
    let result=waitpid(pid,&value,WNOHANG|WUNTRACED|WCONTINUED)
    if result==pid,value&0x7f==0x7f {
      queue.asyncAfter(deadline:.now()+0.025){self.pollChild()};return
    }
    if result==pid || result<0&&errno==ECHILD {
      reaped=true;status=value;if life>=0{close(life);life = -1};finish();return
    }
    queue.asyncAfter(deadline:.now()+0.025){self.pollChild()}
  }
  private func finish() {
    guard reaped,readerDone,!finished else{return}
    closeGameLifetime()
    lock.lock();finished=true;if health>=0{close(health);health = -1};lock.unlock()
    // Only the native guardian removes the marker after verified child reaping
    // and exact-prefix server cleanup. Never erase a failed/quarantined marker
    // merely because a wrapper or guard process exited.
    let callbacks=waiters;waiters.removeAll();let result=status
    DispatchQueue.main.async{
      self.onEvent(["stage":"supervisor_exit","exitCode":(result&0x7f)==0 ? (result>>8)&0xff:-1,"signal":result&0x7f])
      self.onExit();for callback in callbacks{callback()}
    }
  }
  deinit{if health>=0{close(health)};if life>=0{close(life)}}
}
