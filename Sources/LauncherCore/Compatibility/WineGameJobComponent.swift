// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import CryptoKit

public struct WineGameJobComponent {
  public let executable: URL
  public let sha256: String
  public var directory: URL { executable.deletingLastPathComponent() }
  public static func install(project: URL, paths: LauncherPaths) throws -> Self {
    let source=project.appendingPathComponent("Build/ReadyWineJob.exe")
    guard try ArchitectureProbe.inspect(source) == .x86_64 else {
      throw LauncherError.unavailable(loc("Il supervisore Windows dei giochi non è installato."))
    }
    let data=try Data(contentsOf:source)
    guard data.count<=256*1024 else{throw LauncherError.invalid(loc("Supervisore Windows non valido."))}
    let sha=SHA256.hash(data:data).map{String(format:"%02x",$0)}.joined()
    let relative="Components/SessionTools/wine-job-"+sha
    try SafePath.requireDirectoryChain(relative,under:paths.root)
    let directory=paths.root.appendingPathComponent(relative)
    try FileManager.default.createDirectory(at:directory,withIntermediateDirectories:true,attributes:[.posixPermissions:0o700])
    let target=directory.appendingPathComponent("ReadyWineJob.exe")
    if FileManager.default.fileExists(atPath:target.path) {
      guard (try?FileManager.default.destinationOfSymbolicLink(atPath:target.path))==nil,
        try Data(contentsOf:target)==data else{throw LauncherError.invalid(loc("Supervisore Windows modificato."))}
    }else{try AtomicFile.writePrivate(data,to:target)}
    return Self(executable:target,sha256:sha)
  }
}
