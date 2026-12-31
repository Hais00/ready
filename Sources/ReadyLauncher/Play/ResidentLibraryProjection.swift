// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import Foundation
import Metal
import LauncherCore

@MainActor
private final class ResidentLibraryProjection {
  private let canvas: MetalCanvas
  let model: DisplayLibraryState

  init(dataRoot: URL, device: MTLDevice) throws {
    let paths = LauncherPaths(root: dataRoot)
    let state = LibraryProtobufCodec.decodeState(from: try Data(contentsOf: paths.library))
    canvas = MetalCanvas(frame: CGRect(x: 0, y: 0, width: 1920, height: 1080), device: device)
    canvas.externalLibraryActive = true
    canvas.theme = ReadySetupRecord.read(in:dataRoot)?.color ?? .violet
    canvas.state = state
    model = try DisplayLibraryState(canvas: canvas)
    try model.write(page: "library", activeGame: "")
    model.onArtworkChange = { [weak self] in
      try? self?.model.write(page: "library", activeGame: "")
    }
  }
}

// These C entry points are called by the Qt module on the Cocoa main thread.
@MainActor
@_cdecl("ready_resident_model_open")
public func readyResidentModelOpen(_ root: UnsafePointer<CChar>?,
                                   _ owner: UnsafeMutablePointer<UnsafeMutableRawPointer?>?) -> UnsafeMutablePointer<CChar>? {
  guard let root, let owner, owner.pointee == nil, let device = MTLCreateSystemDefaultDevice() else { return nil }
  let directory = String(cString: root)
  guard directory.hasPrefix("/"), directory != "/" else { return nil }
  do {
    let projection = try ResidentLibraryProjection(dataRoot: URL(fileURLWithPath: directory), device: device)
    guard let path = strdup(projection.model.model.path) else {
      projection.model.close()
      return nil
    }
    owner.pointee = Unmanaged.passRetained(projection).toOpaque()
    return path
  } catch {
    FileHandle.standardError.write(Data("Ready: resident model unavailable (\(error.localizedDescription))\n".utf8))
    return nil
  }
}

@MainActor
@_cdecl("ready_resident_model_close")
public func readyResidentModelClose(_ owner: UnsafeMutableRawPointer?) {
  guard let owner else { return }
  let projection = Unmanaged<ResidentLibraryProjection>.fromOpaque(owner).takeRetainedValue()
  projection.model.close()
}
