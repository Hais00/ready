// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import Darwin
import LauncherCore

/// Independently versioned source-built codecs; no prefix DLL replacement.
struct WineMediaRuntimeBinding {
  let root:URL
  private struct Selection:Decodable {let schema:Int;let root:String;let manifestSHA256:String}
  private struct Manifest:Decodable {
    struct Entry:Decodable {let path:String;let sha256:String}
    let schema:Int;let kind:String;let runtimeID:String;let architecture:String
    let inProcessPlugins:Bool;let files:[Entry]
  }
  private static let lock=NSLock()
  private static var checked:[String:String]=[:]
  private static func protected(_ url:URL,directory:Bool=false)throws->stat {
    var s=stat()
    guard url.resolvingSymlinksInPath()==url.standardizedFileURL,lstat(url.path,&s)==0,
      s.st_uid==getuid(),s.st_mode&0o022==0,
      s.st_mode&S_IFMT == (directory ? S_IFDIR:S_IFREG)
    else{throw LauncherError.invalid(loc("Componente multimediale Wine non valido."))}
    return s
  }
  private static func verify(_ url:URL,sha256:String)throws {
    let s=try protected(url)
    guard sha256.count==64,sha256.utf8.allSatisfy({(48...57).contains($0)||(97...102).contains($0)})
    else{throw LauncherError.invalid(loc("Firma del componente multimediale non valida."))}
    let signature="\(s.st_dev):\(s.st_ino):\(s.st_size):\(s.st_mode):\(s.st_mtimespec.tv_sec):\(s.st_mtimespec.tv_nsec):\(s.st_ctimespec.tv_sec):\(s.st_ctimespec.tv_nsec):\(sha256)"
    lock.lock();let cached=checked[url.path]==signature;lock.unlock()
    if cached{return}
    guard try WineHostedRuntimeBinding.hash(url)==sha256 else{throw LauncherError.invalid(loc("Componente multimediale Wine modificato."))}
    lock.lock();checked[url.path]=signature;lock.unlock()
  }
  static func load(stateRoot:URL,runtime:RuntimeConfiguration)throws->Self? {
    let store=stateRoot.appendingPathComponent("Components/WineMedia")
    let selector=store.appendingPathComponent("selected.json")
    var s=stat()
    if lstat(selector.path,&s) != 0 {
      if errno==ENOENT{return nil}
      throw LauncherError.invalid(loc("Selezione multimediale Wine non leggibile."))
    }
    _=try protected(store,directory:true);s=try protected(selector)
    guard s.st_mode&0o077==0,s.st_size>0,s.st_size<65536 else{throw LauncherError.invalid(loc("Selezione multimediale Wine non privata."))}
    let selection=try JSONDecoder().decode(Selection.self,from:Data(contentsOf:selector))
    let root=URL(fileURLWithPath:selection.root)
    guard selection.schema==1,root.deletingLastPathComponent()==store,
      root.lastPathComponent=="media-"+selection.manifestSHA256.prefix(24)
    else{throw LauncherError.invalid(loc("Percorso multimediale Wine non previsto."))}
    _=try protected(root,directory:true)
    let manifestURL=root.appendingPathComponent("manifest.json")
    guard try protected(manifestURL).st_size<=1024*1024 else{throw LauncherError.invalid(loc("Manifest multimediale troppo grande."))}
    try verify(manifestURL,sha256:selection.manifestSHA256)
    let manifest=try JSONDecoder().decode(Manifest.self,from:Data(contentsOf:manifestURL))
    guard manifest.schema==1,manifest.kind=="ready-wine-media",manifest.runtimeID==runtime.runtimeIdentity,
      manifest.architecture=="x86_64",manifest.inProcessPlugins,!manifest.files.isEmpty,manifest.files.count<2048
    else{throw LauncherError.invalid(loc("Decoder multimediali incompatibili con il runtime Wine."))}
    var expected:Set<String>=["manifest.json"],directories=Set<String>()
    for file in manifest.files {
      let parts=file.path.split(separator:"/",omittingEmptySubsequences:false)
      guard !file.path.hasPrefix("/"),parts.allSatisfy({!$0.isEmpty && $0 != "." && $0 != ".."}),expected.insert(file.path).inserted
      else{throw LauncherError.invalid(loc("Inventario multimediale Wine non valido."))}
      let url=root.appendingPathComponent(file.path)
      try verify(url,sha256:file.sha256)
      var parent=url.deletingLastPathComponent()
      while parent != root{directories.insert(String(parent.path.dropFirst(root.path.count+1)));parent=parent.deletingLastPathComponent()}
    }
    guard expected.contains("wine/x86_64-windows/winegstreamer.dll"),expected.contains("wine/x86_64-unix/winegstreamer.so"),
      expected.contains("dependencies/lib/gstreamer-1.0/libgstlibav.dylib")
    else{throw LauncherError.invalid(loc("Decoder WMA Wine incompleto."))}
    var failed=false,found=Set<String>()
    guard let walk=FileManager.default.enumerator(at:root,includingPropertiesForKeys:nil,errorHandler:{_,_ in failed=true;return false})
    else{throw LauncherError.invalid(loc("Archivio multimediale Wine non leggibile."))}
    for case let url as URL in walk {
      let relative=String(url.path.dropFirst(root.path.count+1))
      guard expected.contains(relative)||directories.contains(relative) else{throw LauncherError.invalid(loc("File multimediale Wine non previsto."))}
      _=try protected(url,directory:directories.contains(relative));found.insert(relative)
    }
    guard !failed,found==expected.union(directories) else{throw LauncherError.invalid(loc("Archivio multimediale Wine incompleto."))}
    return Self(root:root)
  }
  var environment:[String:String]{["READY_WINE_MEDIA_ROOT":root.path]}
  /// Wine's PE loader requires a System32 image even when WINEDLLPATH resolves
  /// its matching Unix module centrally. Called under the session prefix lease,
  /// before launching any game, never from an audio callback or live update.
  func prepare(prefix:URL)throws {
    let source=root.appendingPathComponent("wine/x86_64-windows/winegstreamer.dll")
    let target=prefix.appendingPathComponent("drive_c/windows/system32/winegstreamer.dll")
    let marker=prefix.appendingPathComponent(".ready/media-codec-sha256")
    let expected=try WineHostedRuntimeBinding.hash(source)
    try SafePath.requireDirectoryChain("drive_c/windows/system32",under:prefix)
    try SafePath.requireDirectoryChain(".ready",under:prefix)
    var s=stat()
    if lstat(target.path,&s)==0 {
      _=try Self.protected(target)
      let current=try WineHostedRuntimeBinding.hash(target)
      if current==expected{return}
      _=try Self.protected(marker)
      guard (try String(contentsOf:marker,encoding:.utf8))==current
      else{throw LauncherError.invalid(loc("Il prefix contiene un decoder Wine personalizzato: aggiornamento automatico annullato."))}
    }else if errno != ENOENT{throw LauncherError.invalid(loc("Decoder del prefix non accessibile."))}
    let temporary=target.deletingLastPathComponent().appendingPathComponent(".ready-media-"+UUID().uuidString)
    defer{try?FileManager.default.removeItem(at:temporary)}
    if Darwin.clonefile(source.path,temporary.path,UInt32(CLONE_NOFOLLOW)) != 0{try FileManager.default.copyItem(at:source,to:temporary)}
    try FileManager.default.setAttributes([.posixPermissions:0o644],ofItemAtPath:temporary.path)
    guard try WineHostedRuntimeBinding.hash(temporary)==expected,Darwin.rename(temporary.path,target.path)==0
    else{throw LauncherError.failed(loc("Impossibile preparare il decoder multimediale Wine."))}
    try AtomicFile.writePrivate(Data(expected.utf8),to:marker)
  }
}
