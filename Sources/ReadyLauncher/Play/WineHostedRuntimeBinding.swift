// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CryptoKit
import Darwin
import LauncherCore

/// A locally installed, versioned driver component. Availability is explicit;
/// merely finding a Wine binary does not enable same-window presentation.
struct WineHostedRuntimeBinding: Decodable {
  struct File: Decodable {
    let path:String
    let sha256:String
    var url:URL {URL(fileURLWithPath:path)}
    func validate(executable:Bool=false)throws {
      var info=stat()
      guard path.hasPrefix("/"),url.standardizedFileURL.path==path,
        url.resolvingSymlinksInPath().path==path,lstat(path,&info)==0,
        info.st_mode&S_IFMT==S_IFREG,info.st_uid==getuid(),info.st_mode&0o022==0,
        !executable || info.st_mode&0o111 != 0,
        sha256.utf8.count==64,sha256.utf8.allSatisfy({(48...57).contains($0)||(97...102).contains($0)}),
        try WineHostedRuntimeBinding.hash(url)==sha256
      else{throw LauncherError.invalid(loc("Componente della finestra Wine modificato o non valido."))}
    }
  }
  let schema:Int
  let engine:String
  let runtimeID:String
  let architectures:[String]
  let capabilities:[String]?
  let bundlePackageSHA256: String?
  var supportsWindowSessions:Bool{capabilities?.contains("window-session-v1")==true}
  let runtimeLauncher:File
  let launcher:File
  let wineExecutable:File
  let wineserver:File
  let driver:File
  let driverPE:File
  let bridge:File
  let runtimeOverlay:File

  static func load(stateRoot:URL,runtime:RuntimeConfiguration,plan:LaunchPlan,
                   variant:GameVariant,provisionIfMissing:Bool=false)throws->WineHostedRuntimeBinding {
    guard plan.localAppleExternalOutputSelection == nil else {
      throw LauncherError.unavailable(loc("The local Wine window bridge cannot present an explicit external-display output request."))
    }
    guard case .local(let engine) = plan.graphicsExecution else {
      throw LauncherError.unavailable(loc("The local Wine window bridge cannot present a remote Vulkan adapter."))
    }
    guard let target=variant.executable else{throw LauncherError.invalid(loc("Eseguibile Windows assente."))}
    let targetURL=URL(fileURLWithPath:target)
    let input=try FileHandle(forReadingFrom:targetURL);defer{try?input.close()}
    let header=try input.read(upToCount:2)
    let architecture=try ArchitectureProbe.inspect(targetURL)
    guard header==Data([0x4d,0x5a]),architecture == .x86_64,
      variant.architecture == .unknown || variant.architecture == architecture
    else{throw LauncherError.unavailable(loc("La finestra Wine richiede un eseguibile PE64 AMD64 verificato."))}
    let directory=stateRoot.appendingPathComponent("Components/WineHosting").appendingPathComponent(engine.rawValue)
    let identity=runtime.runtimeIdentity
    let key=SHA256.hash(data:Data(identity.utf8)).map{String(format:"%02x",$0)}.joined()
    let catalog=directory.appendingPathComponent("Runtimes/\(key).json")
    let legacy=directory.appendingPathComponent("selected.json")
    let runtimeLauncher = URL(fileURLWithPath: plan.executable).resolvingSymlinksInPath()
    guard let server = runtime.engineWineServers?[engine.rawValue] ?? runtime.wineServer else {
      throw LauncherError.unavailable(loc("Wineserver del motore selezionato non disponibile."))
    }
    let runtimeServer = URL(fileURLWithPath: server).resolvingSymlinksInPath()
    let support = FrontendSupportPaths(paths: LauncherPaths(root: stateRoot))
    let package = support.runtimeRoot.appendingPathComponent("wine-hosting-package.json")
    let packageHash = FrontendSupportPaths.isBundledWineRuntime(support.runtimeRoot)
      && FileManager.default.fileExists(atPath: package.path) ? try hash(package) : nil
    func matchesProvider(_ binding: Self) -> Bool {
      binding.runtimeID == identity && binding.engine == engine.rawValue
        && binding.runtimeLauncher.url == runtimeLauncher && binding.wineserver.url == runtimeServer
        && binding.bundlePackageSHA256 == packageHash
    }
    var selected=try readSelection(catalog) ?? readSelection(legacy)
    if selected.map(matchesProvider) != true {
      if provisionIfMissing {
        try provision(stateRoot:stateRoot,engine:engine,runtimeID:identity)
        selected=try readSelection(catalog)
      } else {
        selected=nil
      }
    }
    guard let binding=selected else {
      throw LauncherError.unavailable(loc("Per questo runtime manca un pacchetto Wine verificato per la finestra di Ready."))
    }
    guard binding.schema == 1, binding.architectures == ["x86_64"], matchesProvider(binding)
    else{throw LauncherError.unavailable(loc("Il componente della finestra Wine non corrisponde al runtime o all’architettura selezionati."))}
    for file in [binding.runtimeLauncher,binding.launcher,binding.wineExecutable,binding.wineserver]{try file.validate(executable:true)}
    for file in [binding.driver,binding.driverPE,binding.bridge]{try file.validate()}
    try binding.runtimeOverlay.validate()
    let arch=try NativeBinaryProbe.inspect(binding.wineExecutable.url)
    guard arch == .x86_64 || arch == .universal else{throw LauncherError.invalid(loc("Loader Wine Mach-O non compatibile."))}
    try binding.validateDriverStage()
    try binding.validateRuntimeOverlay()
    return binding
  }

  private static func readSelection(_ url:URL)throws->Self? {
    var info=stat()
    if lstat(url.path,&info) != 0,errno==ENOENT{return nil}
    guard info.st_mode&S_IFMT==S_IFREG,info.st_uid==getuid(),info.st_mode&0o077==0,
      info.st_size>0,info.st_size<=65536,url.resolvingSymlinksInPath()==url.standardizedFileURL
    else{throw LauncherError.invalid(loc("Selezione del driver Wine di Ready non valida."))}
    return try JSONDecoder().decode(Self.self,from:Data(contentsOf:url))
  }

  private static func provision(stateRoot:URL,engine:GraphicsEngine,runtimeID:String)throws {
    let paths=LauncherPaths(root:stateRoot)
    let support=FrontendSupportPaths(paths:paths)
    let config=FrontendSupportPaths.configuration(paths:paths,runtimeRoot:support.runtimeRoot)
    let installer=support.codeRoot.appendingPathComponent("Scripts/install_wine_hosted_component.py")
    let process=Process()
    process.executableURL=try StoreToolsLocation.installerPython(project:support.codeRoot)
    process.arguments=["-E","-s","-B",installer.path,"--runtime-config",config.resolvingSymlinksInPath().path,
      "--state-root",stateRoot.resolvingSymlinksInPath().path,"--engine",engine.rawValue,"--provision",runtimeID]
    let pipe=Pipe()
    process.standardOutput=pipe
    process.standardError=pipe
    try process.run()
    let output=pipe.fileHandleForReading.readDataToEndOfFile()
    process.waitUntilExit()
    guard process.terminationStatus==0 else {
      let detail=String(decoding:output.suffix(2048),as:UTF8.self).trimmingCharacters(in:.whitespacesAndNewlines)
      throw LauncherError.unavailable(detail.isEmpty ? loc("Installazione automatica del driver Wine non riuscita.") : detail)
    }
  }

  /// NT opens of the staged PE driver are brokered by the shared wineserver.
  /// These verified code directories are read-only additions, never data roots.
  var sessionCodeReadRoots:[URL] {
    let stage=driver.url.deletingLastPathComponent().deletingLastPathComponent()
    let projection=wineExecutable.url.deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
    return [stage,projection]
  }

  private struct Overlay:Decodable {
    struct Entry:Decodable {
      let path:String
      let type:String
      let source:String?
      let target:String?
      let targetKind:String?
      let sha256:String?
    }
    let schema:Int
    let kind:String
    let architecture:String
    let root:String
    let runtimeRoot:String
    let driverStage:String
    let runtimeLauncher:File
    let launcher:File
    let wineExecutable:File
    let noServerWaitOrKill:Bool
    let entries:[Entry]
  }
  private func validateRuntimeOverlay()throws {
    let data=try Data(contentsOf:runtimeOverlay.url)
    guard data.count<=8*1024*1024 else{throw LauncherError.invalid(loc("Manifest Wine troppo grande."))}
    let manifest=try JSONDecoder().decode(Overlay.self,from:data)
    let root=URL(fileURLWithPath:manifest.root),source=URL(fileURLWithPath:manifest.runtimeRoot).resolvingSymlinksInPath()
    let stage=driver.url.deletingLastPathComponent().deletingLastPathComponent()
    guard manifest.schema==1,manifest.kind=="ready-wine-runtime-overlay",manifest.architecture=="x86_64",
      root.path.hasPrefix("/"),root.path != "/",root.resolvingSymlinksInPath()==root,
      root != source,!root.path.hasPrefix(source.path+"/"),manifest.noServerWaitOrKill,
      URL(fileURLWithPath:manifest.driverStage).resolvingSymlinksInPath()==stage,
      manifest.runtimeLauncher.path==runtimeLauncher.path,manifest.runtimeLauncher.sha256==runtimeLauncher.sha256,
      manifest.launcher.path==launcher.path,manifest.launcher.sha256==launcher.sha256,
      manifest.wineExecutable.path==wineExecutable.path,manifest.wineExecutable.sha256==wineExecutable.sha256,
      wineExecutable.url==root.appendingPathComponent("lib/wine/x86_64-unix/wine"),
      runtimeLauncher.url.deletingLastPathComponent().deletingLastPathComponent()==source,
      !manifest.entries.isEmpty,manifest.entries.count<=16384
    else{throw LauncherError.invalid(loc("La proiezione Wine non corrisponde al runtime selezionato."))}
    var info=stat()
    guard lstat(root.path,&info)==0,info.st_mode&S_IFMT==S_IFDIR,info.st_uid==getuid(),info.st_mode&0o022==0
    else{throw LauncherError.invalid(loc("Proiezione Wine non privata."))}
    let copyPaths:Set<String>=["bin/wine","lib/wine/x86_64-unix/wine","lib/wine/x86_64-unix/ntdll.so"]
    var expected=Set<String>(),directories=Set<String>(),copies=Set<String>()
    func fromSource(_ url:URL)->Bool {url.path.hasPrefix(source.path+"/")}
    for entry in manifest.entries {
      guard !entry.path.isEmpty,!entry.path.hasPrefix("/"),
        entry.path.split(separator:"/",omittingEmptySubsequences:false).allSatisfy({!$0.isEmpty && $0 != "." && $0 != ".."}),
        expected.insert(entry.path).inserted else{throw LauncherError.invalid(loc("Percorso duplicato o non valido nella proiezione Wine."))}
      let file=root.appendingPathComponent(entry.path)
      var parent=file.deletingLastPathComponent()
      while parent != root{directories.insert(String(parent.path.dropFirst(root.path.count+1)));parent=parent.deletingLastPathComponent()}
      switch entry.type {
      case "copy":
        guard copyPaths.contains(entry.path),let original=entry.source,let digest=entry.sha256,
          fromSource(URL(fileURLWithPath:original).resolvingSymlinksInPath()),
          URL(fileURLWithPath:original).resolvingSymlinksInPath()==source.appendingPathComponent(entry.path).resolvingSymlinksInPath()
        else{throw LauncherError.invalid(loc("Copia Wine non prevista."))}
        try File(path:file.path,sha256:digest).validate()
        try File(path:URL(fileURLWithPath:original).resolvingSymlinksInPath().path,sha256:digest).validate()
        copies.insert(entry.path)
      case "symlink":
        guard let target=entry.target,target.hasPrefix("/"),lstat(file.path,&info)==0,info.st_mode&S_IFMT==S_IFLNK,
          info.st_uid==getuid(),try FileManager.default.destinationOfSymbolicLink(atPath:file.path)==target
        else{throw LauncherError.invalid(loc("Collegamento Wine modificato."))}
        let resolved=URL(fileURLWithPath:target).resolvingSymlinksInPath()
        guard fromSource(resolved)
          || (resolved==driver.url && entry.path=="lib/wine/x86_64-unix/winemac.so")
          || (resolved==driverPE.url && entry.path=="lib/wine/x86_64-windows/winemac.drv")
        else{throw LauncherError.invalid(loc("Collegamento Wine esterno al provider."))}
        if entry.targetKind=="file",let digest=entry.sha256{try File(path:resolved.path,sha256:digest).validate()}
        else if entry.targetKind=="directory"{
          guard fromSource(resolved),lstat(resolved.path,&info)==0,info.st_mode&S_IFMT==S_IFDIR,
            info.st_uid==getuid(),info.st_mode&0o022==0 else{throw LauncherError.invalid(loc("Directory Wine non valida."))}
        }else{throw LauncherError.invalid(loc("Tipo di collegamento Wine non valido."))}
      default:throw LauncherError.invalid(loc("Tipo di file Wine non previsto."))
      }
    }
    guard copies==copyPaths,
      manifest.entries.contains(where:{$0.path=="lib/wine/x86_64-unix/winemac.so" && $0.target==driver.path}),
      manifest.entries.contains(where:{$0.path=="lib/wine/x86_64-windows/winemac.drv" && $0.target==driverPE.path})
    else{throw LauncherError.invalid(loc("Loader Wine proiettato incompleto."))}
    var enumerationFailed=false,found=Set<String>()
    guard let walk=FileManager.default.enumerator(at:root,includingPropertiesForKeys:nil,errorHandler:{_,_ in enumerationFailed=true;return false})
    else{throw LauncherError.invalid(loc("Proiezione Wine non leggibile."))}
    for case let file as URL in walk {
      let relative=String(file.path.dropFirst(root.path.count+1))
      guard expected.contains(relative)||directories.contains(relative),lstat(file.path,&info)==0,info.st_uid==getuid()
      else{throw LauncherError.invalid(loc("File non previsto nella proiezione Wine."))}
      if directories.contains(relative){guard info.st_mode&S_IFMT==S_IFDIR,info.st_mode&0o022==0 else{throw LauncherError.invalid(loc("Directory Wine modificata."))}}
      found.insert(relative)
    }
    guard !enumerationFailed,found==expected.union(directories) else{throw LauncherError.invalid(loc("Inventario Wine incompleto."))}
  }

  private func validateDriverStage()throws {
    let stage=driver.url.deletingLastPathComponent().deletingLastPathComponent()
    guard driver.url==stage.appendingPathComponent("x86_64-unix/winemac.so"),
      driverPE.url==stage.appendingPathComponent("x86_64-windows/winemac.drv"),
      let enumerator=FileManager.default.enumerator(at:stage,includingPropertiesForKeys:nil)
    else{throw LauncherError.invalid(loc("Archivio del driver Wine non valido."))}
    let expected:Set<String>=[driver.path,driverPE.path,
      stage.appendingPathComponent("x86_64-unix").path,stage.appendingPathComponent("x86_64-windows").path]
    var found=Set<String>()
    for case let file as URL in enumerator{
      var info=stat()
      guard expected.contains(file.path),lstat(file.path,&info)==0,
        info.st_uid==getuid(),info.st_mode&0o022==0,
        info.st_mode&S_IFMT==S_IFREG || info.st_mode&S_IFMT==S_IFDIR
      else{throw LauncherError.invalid(loc("Il componente Wine contiene file non previsti."))}
      found.insert(file.path)
    }
    guard found==expected else{throw LauncherError.invalid(loc("Driver Wine incompleto."))}
  }

  func presentationBinding(target:URL)throws->SessionWinePresentationBinding {
    let target=target.resolvingSymlinksInPath()
    return .init(launcher:launcher.url,launcherSHA256:launcher.sha256,
      loader:wineExecutable.url,loaderSHA256:wineExecutable.sha256,
      driver:driver.url,driverSHA256:driver.sha256,
      driverPE:driverPE.url,driverPESHA256:driverPE.sha256,
      windowsExecutable:target,windowsExecutableSHA256:try Self.hash(target),windowSessions:supportsWindowSessions)
  }

  static func hash(_ url:URL)throws->String {
    let input=try FileHandle(forReadingFrom:url);defer{try?input.close()}
    var hash=SHA256()
    while let bytes=try input.read(upToCount:1024*1024),!bytes.isEmpty{hash.update(data:bytes)}
    return hash.finalize().map{String(format:"%02x",$0)}.joined()
  }
}
