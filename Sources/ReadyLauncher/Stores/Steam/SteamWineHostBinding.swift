// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CryptoKit
import Darwin
import Security
@preconcurrency import LauncherCore

/// Versioned external Windows runtime, independent of any game/profile prefix.
/// Proprietary Valve files are pinned inputs, never launcher source artifacts.
struct SteamWineHostBinding: Sendable {
  struct Asset: Codable, Sendable { let path:String;let sha256:String }
  private struct Selector:Decodable {let schema:Int;let kind:String;let manifestPath:String;let manifestSHA256:String}
  private struct Manifest:Decodable {
    let schema:Int;let kind:String;let architecture:String;let upstreamCommit:String
    let assets:[String:Asset];let files:[Asset];let readRoots:[String];let dependencyRoot:String;let vulkanRoot:String
    let loginPolicies:[String]?
    let guardianProtocol:Int?
  }
  let manifest:URL
  let manifestSHA256:String
  let architecture:BinaryArchitecture
  fileprivate let assets:[String:Asset]
  let files:[Asset]
  let readRoots:[URL]
  let dependencyRoot:URL;let vulkanRoot:URL
  let loginPolicies:[String]
  let guardianProtocol:Int?
  private var nativeWorkerPin: String? = nil
  var workerPath: URL { path("nativeHost") }
  var wineWorkerArguments: [String] { [Self.windows(workerPath)] }
  // Existing Linux session ABI reserves a third read-only mount for the old runtime.
  var reservedMount: String {
    let directory = workerPath.deletingLastPathComponent()
    let reserved = directory.appendingPathComponent("reserved")
    return FileManager.default.fileExists(atPath:reserved.path) && reserved.resolvingSymlinksInPath().path == reserved.path
      ? reserved.path : directory.path
  }
  var sessionBindingDigest: String {
    guard let nativeWorkerPin else { return manifestSHA256 }
    return Self.digest(Data(("ready-steam-wine-cpp-worker-v1\0" + manifestSHA256 + "\0" + nativeWorkerPin).utf8))
  }
  var usesInProcessEngine: Bool {
    RuntimeConfiguration.inProcessBundle(wine: path("wine"), wineserver: path("wineserver")) != nil
  }
  var supportsCachedLoginCandidate:Bool {architecture == .x86_64 && loginPolicies.contains("cached-first-candidate-v1") && loginPolicies.contains("cached-first-revision-v1")}
  var supportsResidentReactivation:Bool {loginPolicies.contains("resident-reactivation-v1") && loginPolicies.contains("resident-platform-parking-v1")}
  var supportsDistinctLogonInstance:Bool {architecture == .x86_64 && loginPolicies.contains("distinct-logon-instance-v1")}
  enum Failure:Error {case missing,invalid,changed,unsupported,invalidGame,ambiguousSDK}
  func path(_ key:String)->URL {URL(fileURLWithPath:assets[key]!.path)}
  var workerDigest: String { nativeWorkerPin ?? assets["nativeHost"]!.sha256 }
  /// Both bytes and canonical provider location identify a session runtime.
  /// Identical Wine builds at different paths must not share a mutable selector.
  /// NUL framing is identical to the offline component builder.
  static func runtimeSelectionKey(wine:URL,wineserver:URL)throws->String {
    let loader=wine.resolvingSymlinksInPath(),server=wineserver.resolvingSymlinksInPath()
    let fields=["ready-steam-wine-runtime-location-v2",loader.path,try hash(loader),server.path,try hash(server)]
    return digest(Data(fields.joined(separator:"\0").utf8))
  }
  static func load(stateRoot:URL,architecture:BinaryArchitecture,wine:URL?=nil,wineserver:URL?=nil)throws->Self {
    guard architecture == .x86_64 || architecture == .x86 else{throw Failure.unsupported}
    var root=stateRoot.resolvingSymlinksInPath().appendingPathComponent("Components/SteamWineHost/"+architecture.rawValue)
    guard (wine==nil)==(wineserver==nil) else{throw Failure.invalid}
    if let wine,let wineserver {
      let loader=wine.resolvingSymlinksInPath(),server=wineserver.resolvingSymlinksInPath()
      let runtimeKey=try runtimeSelectionKey(wine:loader,wineserver:server)
      root.appendPathComponent("runtimes/"+runtimeKey)
    }
    let selectorURL=root.appendingPathComponent("selected.json")
    guard FileManager.default.fileExists(atPath:selectorURL.path)else{throw Failure.missing}
    let bytes=try privateFile(selectorURL,limit:16384)
    let selection=try JSONDecoder().decode(Selector.self,from:bytes)
    guard selection.schema==1,selection.kind=="ready-steam-wine-host-selection-v1",!selection.manifestPath.hasPrefix("/"),
      selection.manifestPath.split(separator:"/",omittingEmptySubsequences:false).allSatisfy({!$0.isEmpty && $0 != "." && $0 != ".."}),
      !selection.manifestPath.contains("\\") else{throw Failure.invalid}
    let result=try load(manifest:root.appendingPathComponent(selection.manifestPath),sha256:selection.manifestSHA256,architecture:architecture)
    if result.usesInProcessEngine, result.guardianProtocol != 2 { throw Failure.missing }
    if let wine,let wineserver {
      guard result.path("wine")==wine.resolvingSymlinksInPath(),result.path("wineserver")==wineserver.resolvingSymlinksInPath() else{throw Failure.invalid}
    }
    return result
  }
  struct NativeWorkerReceipt: Decodable {
    let schema: Int
    let kind: String
    let architecture: String
    let `protocol`: Int
    let path: String
    let sha256: String
  }
  struct PackagedWorkerInventory: Decodable {
    struct Entry: Decodable {
      let path: String
      let sha256: String
      let size: UInt64
    }
    let files: [Entry]
  }
  static let nativeReceiptRelative = "native/x86_64/worker.json"
  static let nativeWorkerRelative = "native/x86_64/ReadySteamHost.exe"
  private static let packagedWorkerRoot = "Build/ReadySteamWineHost/"

  static func validateNativeWorkerReceipt(
    data: Data, inventory: PackagedWorkerInventory, executableDigest: String, executableSize: UInt64,
    architecture: BinaryArchitecture = .x86_64
  ) throws -> String {
    guard architecture == .x86_64 || architecture == .x86 else { throw Failure.unsupported }
    let nativeReceiptRelative = "native/\(architecture.rawValue)/worker.json"
    let nativeWorkerRelative = "native/\(architecture.rawValue)/ReadySteamHost.exe"
    let receipt = try JSONDecoder().decode(NativeWorkerReceipt.self, from: data)
    guard receipt.schema == 1, receipt.kind == "ready-steam-wine-cpp-worker-v1",
          receipt.architecture == architecture.rawValue, receipt.protocol == 1, receipt.path == nativeWorkerRelative,
          receipt.sha256.utf8.count == 64,
          receipt.sha256.utf8.allSatisfy({ (48...57).contains($0) || (97...102).contains($0) })
    else { throw Failure.invalid }
    func entry(_ path: String) throws -> PackagedWorkerInventory.Entry {
      let matches = inventory.files.filter { $0.path == packagedWorkerRoot + path }
      guard matches.count == 1 else { throw Failure.invalid }
      return matches[0]
    }
    let metadata = try entry(nativeReceiptRelative)
    let binary = try entry(nativeWorkerRelative)
    guard metadata.size == data.count, metadata.sha256 == digest(data),
          binary.size == executableSize, binary.sha256 == executableDigest,
          receipt.sha256 == executableDigest
    else { throw Failure.changed }
    return receipt.sha256
  }

  private static func signedNativeWorkerPin(project: URL, architecture: BinaryArchitecture) throws -> String? {
    guard architecture == .x86_64 || architecture == .x86 else { throw Failure.unsupported }
    let nativeReceiptRelative = "native/\(architecture.rawValue)/worker.json"
    let nativeWorkerRelative = "native/\(architecture.rawValue)/ReadySteamHost.exe"
    guard let support = Bundle.main.resourceURL?.appendingPathComponent("ReadySupport").resolvingSymlinksInPath(),
          support.path == project.resolvingSymlinksInPath().path
    else { throw Failure.missing }

    var running: SecCode?
    var application: SecStaticCode?
    let noNetwork: UInt32 = 1 << 29
    guard SecCodeCopySelf(SecCSFlags(rawValue: 0), &running) == errSecSuccess, let running,
          SecCodeCopyStaticCode(running, SecCSFlags(rawValue: 0), &application) == errSecSuccess,
          let application,
          SecStaticCodeCheckValidity(application, SecCSFlags(rawValue: noNetwork | kSecCSStrictValidate), nil) == errSecSuccess
    else { throw Failure.changed }

    let inventoryFile = support.appendingPathComponent("frontend-package.json")
    let inventoryBytes = try signedPackageFile(inventoryFile, limit: 32 * 1024 * 1024)
    let inventory = try JSONDecoder().decode(PackagedWorkerInventory.self, from: inventoryBytes)
    let folder = support.appendingPathComponent(packagedWorkerRoot)
    guard FileManager.default.fileExists(atPath:folder.appendingPathComponent(nativeReceiptRelative).path) else { throw Failure.unsupported }
    let receipt = try signedPackageFile(folder.appendingPathComponent(nativeReceiptRelative), limit: 16384)
    let executable = folder.appendingPathComponent(nativeWorkerRelative)
    guard try SteamWineGameSelection.pe(executable, workerExecutable: true) == architecture else { throw Failure.unsupported }
    let inspected = try inspectFile(executable, allowRootOwner: true)
    return try validateNativeWorkerReceipt(data: receipt, inventory: inventory,
      executableDigest: inspected.digest, executableSize: inspected.size, architecture:architecture)
  }

  private static func signedPackageFile(_ path: URL, limit: Int) throws -> Data {
    try canonical(path)
    let fd = open(path.path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)
    guard fd >= 0 else { throw Failure.missing }
    defer { close(fd) }
    var info = stat()
    guard fstat(fd, &info) == 0, info.st_mode & S_IFMT == S_IFREG,
          info.st_uid == getuid() || info.st_uid == 0, info.st_mode & 0o022 == 0,
          info.st_size > 0, info.st_size <= limit else { throw Failure.invalid }
    let file = FileHandle(fileDescriptor: fd, closeOnDealloc: false)
    let data = try file.readToEnd() ?? Data()
    guard data.count == info.st_size else { throw Failure.changed }
    return data
  }

  private func selectingWorker(_ pin: String?) throws -> Self {
    guard let pin else { throw Failure.missing }
    guard let native = assets["nativeHost"] else { throw Failure.missing }
    let path = URL(fileURLWithPath: native.path)
    guard native.sha256 == pin,
          path == manifest.deletingLastPathComponent().appendingPathComponent("ReadySteamHost.exe"),
          files.contains(where: { $0.path == native.path && $0.sha256 == pin }),
          try SteamWineGameSelection.pe(path, workerExecutable: true) == architecture, try Self.hash(path) == pin
    else { throw Failure.changed }
    var selected = self
    selected.nativeWorkerPin = pin
    return selected
  }

  func reloaded(stateRoot: URL, wine: URL, wineserver: URL) throws -> Self {
    try Self.load(stateRoot: stateRoot, architecture: architecture, wine: wine, wineserver: wineserver)
      .selectingWorker(nativeWorkerPin)
  }

  static func loadForLaunch(stateRoot: URL, project: URL, configuration: URL,
                            architecture: BinaryArchitecture, wine: URL, wineserver: URL) throws -> Self {
    let nativePin = try signedNativeWorkerPin(project: project, architecture: architecture)
    do {
      return try load(stateRoot: stateRoot, architecture: architecture, wine: wine, wineserver: wineserver)
        .selectingWorker(nativePin)
    } catch Failure.missing {
      let worker = project.appendingPathComponent("Build/ReadySteamWineHost", isDirectory: true)
      let installer = project.appendingPathComponent("Scripts/install_steam_wine_host.py")
      guard FileManager.default.isExecutableFile(atPath: worker.appendingPathComponent("ready-steam-wine-guardian").path),
        FileManager.default.isReadableFile(atPath: installer.path) else {
        throw LauncherError.unavailable(loc("Il pacchetto di Ready non contiene il componente Steam Windows da preparare."))
      }
      let process = Process(), finished = DispatchSemaphore(value: 0)
      process.executableURL = try StoreToolsLocation.installerPython(project: project)
      process.arguments = ["-E", "-s", "-B", installer.path, "--state-root", stateRoot.path, "--worker", worker.path,
        "--wine-config", configuration.path, "--wine-binary", wine.path, "--wine-server", wineserver.path,
        "--architecture", architecture.rawValue]
      process.environment = ["PATH": "/usr/bin:/bin", "PYTHONDONTWRITEBYTECODE": "1"]
      process.standardInput = FileHandle.nullDevice
      process.standardOutput = FileHandle.nullDevice
      process.standardError = FileHandle.nullDevice
      process.terminationHandler = { _ in finished.signal() }
      try process.run()
      guard finished.wait(timeout: .now() + 150) == .success else {
        if process.isRunning { process.terminate() }
        throw LauncherError.unavailable(loc("Tempo scaduto durante il download dei componenti Steam Windows."))
      }
      guard process.terminationStatus == 0 else {
        throw LauncherError.unavailable(loc("Impossibile scaricare o verificare i componenti Steam Windows."))
      }
      return try load(stateRoot: stateRoot, architecture: architecture, wine: wine, wineserver: wineserver)
        .selectingWorker(nativePin)
    }
  }
  static func load(manifest:URL,sha256:String,architecture:BinaryArchitecture)throws->Self {
    let bytes=try privateFile(manifest,limit:2*1024*1024)
    guard digest(bytes)==sha256 else{throw Failure.changed}
    let document=try JSONDecoder().decode(Manifest.self,from:bytes)
    guard document.schema==1,document.kind=="ready-steam-wine-host-binding-v1",document.architecture==architecture.rawValue,
      document.upstreamCommit=="f75720b",
      Set(document.assets.keys).subtracting(["nativeHost","dotnet","host"])==Set(["guardian","client","wine","wineserver"]),
      !document.files.isEmpty,document.files.count<=1024,document.readRoots.count<=8 else{throw Failure.invalid}
    guard document.assets["nativeHost"] != nil else { throw Failure.missing }
    let value=Self(manifest:manifest,manifestSHA256:sha256,architecture:architecture,assets:document.assets,
      files:document.files,readRoots:document.readRoots.map{URL(fileURLWithPath:$0)},dependencyRoot:URL(fileURLWithPath:document.dependencyRoot),vulkanRoot:URL(fileURLWithPath:document.vulkanRoot),loginPolicies:document.loginPolicies ?? [], guardianProtocol:document.guardianProtocol)
    for root in value.readRoots {try directory(root,privateOnly:false)}
    try value.revalidate()
    let client=value.path("client")
    guard client.lastPathComponent == (architecture == .x86_64 ? "steamclient64.dll" : "steamclient.dll"),
          value.workerPath.lastPathComponent=="ReadySteamHost.exe" else{throw Failure.invalid}
    return value
  }
  func revalidate()throws {
    guard Self.digest(try Self.privateFile(manifest,limit:2*1024*1024))==manifestSHA256 else{throw Failure.changed}
    let nativePath = assets["nativeHost"]?.path
    let required = assets.filter { $0.key != "nativeHost" }.map(\.value) +
      files.filter { $0.path != nativePath }
    for asset in required {guard try Self.hash(URL(fileURLWithPath:asset.path))==asset.sha256 else{throw Failure.changed}}
    try revalidateNativeWorker()
  }

  func revalidateNativeWorker() throws {
    guard let nativeWorkerPin else { return }
    guard Self.digest(try Self.privateFile(manifest, limit: 2 * 1024 * 1024)) == manifestSHA256,
          assets["nativeHost"]?.sha256 == nativeWorkerPin, try Self.hash(workerPath) == nativeWorkerPin,
          try SteamWineGameSelection.pe(workerPath, workerExecutable: true) == architecture
    else { throw Failure.changed }
  }

  static func canonical(_ path:URL)throws {
    guard path.isFileURL,path.path.hasPrefix("/"),path.path != "/",!path.path.utf8.contains(0),
      path.standardizedFileURL.path==path.path,path.resolvingSymlinksInPath().path==path.path else{throw Failure.invalid}
  }
  static func directory(_ path:URL,privateOnly:Bool=true)throws {
    try canonical(path);var info=stat()
    guard lstat(path.path,&info)==0,info.st_mode&S_IFMT==S_IFDIR,info.st_uid==getuid(),
      info.st_mode & (privateOnly ? 0o077:0o022)==0 else{throw Failure.invalid}
  }
  /// Foundation abbreviates the canonical Darwin path /private/tmp to /tmp,
  /// which is a symlink. Verify Wine's exact per-user IPC directory using
  /// POSIX canonicalization without changing the general file checks.
  static func wineIPCParent(_ path:URL)throws {
    let expected="/private/tmp/.wine-\(getuid())"
    guard path.isFileURL,path.path==expected,let resolved=realpath(expected,nil) else{throw Failure.invalid}
    defer{free(resolved)}
    var info=stat()
    guard String(cString:resolved)==expected,lstat(expected,&info)==0,
      info.st_mode&S_IFMT==S_IFDIR,info.st_uid==getuid(),info.st_mode&0o077==0
    else{throw Failure.invalid}
  }
  /// Existing profile UUID directories may use different casing on APFS.
  /// Resolve that spelling only after excluding symbolic links in every
  /// component; the general pinned-file/manifest canonical checks stay strict.
  static func resolvedSessionDirectory(_ path:URL)throws->URL {
    guard path.isFileURL,path.path.hasPrefix("/"),path.path != "/",
      !path.path.utf8.contains(0),path.standardizedFileURL.path==path.path
    else{throw Failure.invalid}
    var current=URL(fileURLWithPath:"/",isDirectory:true)
    for component in path.pathComponents.dropFirst(){
      current.appendPathComponent(component,isDirectory:true)
      var info=stat()
      guard lstat(current.path,&info)==0,info.st_mode&S_IFMT==S_IFDIR else{throw Failure.invalid}
    }
    let resolved=path.resolvingSymlinksInPath()
    try directory(resolved)
    return resolved
  }
  static func privateFile(_ path:URL,limit:Int)throws->Data {
    try canonical(path);let fd=open(path.path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);guard fd>=0 else{throw Failure.invalid};defer{close(fd)}
    var s=stat();guard fstat(fd,&s)==0,s.st_mode&S_IFMT==S_IFREG,s.st_uid==getuid(),s.st_mode&0o077==0,s.st_size>0,s.st_size<=limit else{throw Failure.invalid}
    let handle=FileHandle(fileDescriptor:fd,closeOnDealloc:false);let data=try handle.readToEnd() ?? Data()
    guard data.count==s.st_size else{throw Failure.changed};return data
  }
  static func hash(_ path: URL) throws -> String { try inspectFile(path).digest }

  private static func inspectFile(_ path: URL, allowRootOwner: Bool = false) throws -> (digest: String, size: UInt64) {
    try canonical(path)
    let fd = open(path.path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)
    guard fd >= 0 else { throw Failure.invalid }
    defer { close(fd) }
    var before = stat(), after = stat()
    guard fstat(fd, &before) == 0, before.st_mode & S_IFMT == S_IFREG,
          before.st_uid == getuid() || (allowRootOwner && before.st_uid == 0),
          before.st_mode & 0o022 == 0, before.st_size >= 0 else { throw Failure.invalid }
    var value = SHA256(), buffer = [UInt8](repeating: 0, count: 1024 * 1024)
    while true {
      let count = Darwin.read(fd, &buffer, buffer.count)
      if count < 0 && errno == EINTR { continue }
      guard count >= 0 else { throw Failure.invalid }
      if count == 0 { break }
      value.update(data: Data(buffer.prefix(count)))
    }
    guard fstat(fd, &after) == 0, before.st_dev == after.st_dev, before.st_ino == after.st_ino,
          before.st_size == after.st_size, before.st_mtimespec.tv_sec == after.st_mtimespec.tv_sec,
          before.st_mtimespec.tv_nsec == after.st_mtimespec.tv_nsec else { throw Failure.changed }
    return (value.finalize().map { String(format: "%02x", $0) }.joined(), UInt64(before.st_size))
  }
  static func digest(_ bytes:Data)->String {SHA256.hash(data:bytes).map{String(format:"%02x",$0)}.joined()}
  static func windows(_ path:URL)->String {"Z:"+path.path.replacingOccurrences(of:"/",with:"\\")}
}

struct SteamWineGameSelection:Equatable,Sendable {
  let executable:URL;let installation:URL;let sdk:URL
  let executableSHA256:String;let sdkSHA256:String;let architecture:BinaryArchitecture
  static func inspect(game:Game,variant:GameVariant,profile:UUID)throws->Self {
    guard game.store == .steam,let app=UInt32(game.storeID),app>0,app != UInt32.max,
      variant.platform == .windows,variant.installed,game.variants.contains(variant),
      game.profileIDs == nil || game.profileIDs!.contains(profile),let exe=variant.executable else{throw SteamWineHostBinding.Failure.invalidGame}
    let executable=URL(fileURLWithPath:exe),installation=try variant.installationDirectory()
    try SteamWineHostBinding.canonical(executable);try SteamWineHostBinding.directory(installation,privateOnly:false)
    let architecture=try pe(executable)
    guard architecture == .x86_64 || architecture == .x86,variant.architecture == .unknown || variant.architecture==architecture else{throw SteamWineHostBinding.Failure.unsupported}
    let name=architecture == .x86_64 ? "steam_api64.dll":"steam_api.dll"
    let sibling=executable.deletingLastPathComponent().appendingPathComponent(name)
    let sdk:URL
    if FileManager.default.fileExists(atPath:sibling.path) {sdk=sibling}
    else {
      guard let iterator=FileManager.default.enumerator(at:installation,includingPropertiesForKeys:[.isRegularFileKey],options:[.skipsHiddenFiles])else{throw SteamWineHostBinding.Failure.invalidGame}
      var candidates=[URL](),count=0
      for case let path as URL in iterator {
        count+=1;guard count<=100000 else{throw SteamWineHostBinding.Failure.ambiguousSDK}
        if path.lastPathComponent.lowercased()==name,try pe(path)==architecture {candidates.append(path)}
      }
      guard candidates.count==1 else{throw SteamWineHostBinding.Failure.ambiguousSDK};sdk=candidates[0]
    }
    guard sdk.path.hasPrefix(installation.path+"/"),try pe(sdk)==architecture else{throw SteamWineHostBinding.Failure.invalidGame}
    return Self(executable:executable,installation:installation,sdk:sdk,executableSHA256:try SteamWineHostBinding.hash(executable),
      sdkSHA256:try SteamWineHostBinding.hash(sdk),architecture:architecture)
  }
  fileprivate static func pe(_ path:URL, workerExecutable: Bool = false)throws->BinaryArchitecture {
    try SteamWineHostBinding.canonical(path);let file=try FileHandle(forReadingFrom:path);defer{try? file.close()}
    guard let header=try file.read(upToCount:64),header.count==64,header[0]==0x4d,header[1]==0x5a else{throw SteamWineHostBinding.Failure.unsupported}
    let offset=header[0x3c..<0x40].enumerated().reduce(UInt32(0)){$0 | UInt32($1.element)<<($1.offset*8)}
    guard offset>=64,offset<1024*1024 else{throw SteamWineHostBinding.Failure.unsupported};try file.seek(toOffset:UInt64(offset))
    let length = workerExecutable ? 26 : 6
    guard let pe=try file.read(upToCount:length),pe.count==length,Array(pe.prefix(4))==[80,69,0,0] else{throw SteamWineHostBinding.Failure.unsupported}
    if workerExecutable, (pe[22] & 0x02 == 0 || pe[23] & 0x20 != 0 || pe[24] != 0x0b || pe[25] != (pe[4] == 0x4c ? 0x01 : 0x02)) {
      throw SteamWineHostBinding.Failure.unsupported
    }
    switch UInt16(pe[4]) | UInt16(pe[5])<<8 {case 0x8664:return .x86_64;case 0x14c:return .x86;default:throw SteamWineHostBinding.Failure.unsupported}
  }
}
