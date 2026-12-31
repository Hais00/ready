// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CryptoKit
import LauncherCore

/// Apple's D3DMetal, for 64-bit Direct3D 11 and 12 on the Apple GPU. Apple's licence lets these files be passed on
/// unchanged and free of charge, and others do; they are not part of Ready. Its setup fetches them, and only the exact
/// files of Apple's own disk image are accepted, whoever serves them.
enum D3DMetalToolkit {
  static let folder = FileManager.default.homeDirectoryForCurrentUser
    .appendingPathComponent("Library/Application Support/Ready/D3DMetal", isDirectory: true)

  struct Archive: Sendable {
    let url: URL
    let sha256: String
    let size: Int64
  }

  // Scripts/package_d3dmetal.py prints these from Apple's image.
  static let version = "4.0 beta 4"
  static let contents = "923f51dd44f65234dba6cc85ab6a4465cd4e347cb04fb5a936e10d2aca684ad9"
  /// Apple's whole "redist" folder, unchanged. In order: the next one is for when a server fails.
  static let archives = [
    Archive(url: URL(string: "https://github.com/nivogli/nivovk/releases/download/gptk-4.0b4/nivovk-gptk-4.0b4.tar.xz")!,
            sha256: "2d63bac30061282ad99f8a8a66990a00324e3d088a74e0f6d0a45ec1a402b140", size: 27_925_204),
    Archive(url: URL(string: "https://github.com/SELCORE/silver-palace-launcher/releases/download/d3dmetal-4.0b4/gptk-4.0b4-redist.tar.xz")!,
            sha256: "d1584a694ef4b4d77b254f5154af0a71d123597a56562fd02e9598b8c272d713", size: 30_241_088),
  ]

  /// Apple's terms, which every copy of Ready has.
  static func notices(in project: URL) -> URL {
    project.appendingPathComponent("LICENSES/third-party/apple/game-porting-toolkit", isDirectory: true)
  }

  private static let windows = "wine/aarch64-windows", unix = "wine/aarch64-unix"
  private static let framework = "external/D3DMetal.framework", shared = "external/libd3dshared.dylib"

  /// Beside the files: the digest they had when they were installed.
  private static let record = "contents.sha256"

  /// Without reading the files: a launch does.
  static func isInstalled(at root: URL = folder, contents: String = contents) -> Bool {
    (try? String(contentsOf: root.appendingPathComponent(record), encoding: .utf8)) == contents
  }

  /// Before a launch. A damaged copy counts as missing from here on, and the next start of Ready replaces it.
  static func verify(at root: URL = folder, contents: String = contents) -> Bool {
    guard isInstalled(at: root, contents: contents) else { return false }
    if digest(of: root) == contents { return true }
    try? FileManager.default.removeItem(at: root.appendingPathComponent(record))
    return false
  }

  /// The player removed it: Ready does not bring it back by itself.
  static var declined: Bool {
    get { UserDefaults.standard.bool(forKey: "d3dMetal.declined") }
    set { newValue ? UserDefaults.standard.set(true, forKey: "d3dMetal.declined") : UserDefaults.standard.removeObject(forKey: "d3dMetal.declined") }
  }

  /// SHA-256 of the list of all files and links with their contents. The links count: every Unix library must be one
  /// to the same libd3dshared.dylib, whose state they share. Nil when something cannot be read.
  static func digest(of root: URL) -> String? {
    guard let all = FileManager.default.enumerator(atPath: root.path) else { return nil }
    var lines = [String: String]()
    for case let path as String in all where path.hasPrefix("external/") || path.hasPrefix("wine/") {
      if (path as NSString).lastPathComponent.hasPrefix(".") { continue } // the Finder's
      let full = root.appendingPathComponent(path).path
      switch all.fileAttributes?[.type] as? FileAttributeType {
      case .typeDirectory?: continue
      case .typeSymbolicLink?:
        guard let target = try? FileManager.default.destinationOfSymbolicLink(atPath: full) else { return nil }
        lines[path] = "-> " + target
      case .typeRegular?:
        guard let hash = sha256(full) else { return nil }
        lines[path] = hash
      default: return nil
      }
    }
    let list = lines.sorted { $0.key.utf8.lexicographicallyPrecedes($1.key.utf8) }.map { "\($0.key)\t\($0.value)\n" }.joined()
    return hex(SHA256.hash(data: Data(list.utf8)))
  }

  private static func hex(_ digest: SHA256.Digest) -> String { digest.map { String(format: "%02x", $0) }.joined() }

  private static func sha256(_ path: String) -> String? {
    guard let file = FileHandle(forReadingAtPath: path) else { return nil }
    defer { try? file.close() }
    var hash = SHA256()
    do {
      while try autoreleasepool(invoking: {
        guard let part = try file.read(upToCount: 4 << 20), !part.isEmpty else { return false }
        hash.update(data: part)
        return true
      }) {}
    } catch { return nil }
    return hex(hash.finalize())
  }

  /// Returns with Apple's files in place. Fetches them when they are missing, damaged or of another version, and
  /// leaves the folder as it was if that fails. Blocks for up to `limit`: not for the main thread.
  static func install(at root: URL = folder, contents: String = contents, from archives: [Archive] = archives, notices: URL,
                      limit: TimeInterval = 1800, progress: @escaping @Sendable (Double) -> Void = { _ in }) throws {
    let end = Date(timeIntervalSinceNow: limit)
    if digest(of: root) == contents { return try Data(contents.utf8).write(to: root.appendingPathComponent(record), options: .atomic) }
    let fm = FileManager.default, parent = root.deletingLastPathComponent(), prefix = ".D3DMetal-"
    try fm.createDirectory(at: parent, withIntermediateDirectories: true)
    // What an interrupted Ready left.
    for name in (try? fm.contentsOfDirectory(atPath: parent.path)) ?? [] where name.hasPrefix(prefix) {
      try? fm.removeItem(at: parent.appendingPathComponent(name))
    }
    let space = try? parent.resourceValues(forKeys: [.volumeAvailableCapacityKey, .volumeAvailableCapacityForImportantUsageKey])
    if let space, let free = space.volumeAvailableCapacity,
       max(Int64(free), space.volumeAvailableCapacityForImportantUsage ?? 0) < 300_000_000 { throw POSIXError(.ENOSPC) }
    let work = parent.appendingPathComponent(prefix + UUID().uuidString, isDirectory: true)
    try fm.createDirectory(at: work, withIntermediateDirectories: false)
    defer { try? fm.removeItem(at: work) }
    var failure: Error = LauncherError.unavailable(loc("Nessun server disponibile."))
    for (number, archive) in archives.enumerated() where end.timeIntervalSinceNow > 0 {
      do {
        let file = work.appendingPathComponent("\(number).tar.xz")
        try Fetch.run(archive, to: file, limit: end.timeIntervalSinceNow, progress: progress)
        guard sha256(file.path) == archive.sha256 else { throw LauncherError.invalid(loc("Il file scaricato è danneggiato.")) }
        let made = try unpack(file, in: work.appendingPathComponent("\(number)", isDirectory: true))
        guard digest(of: made) == contents else { throw LauncherError.invalid(loc("I file scaricati non sono quelli originali di Apple.")) }
        for item in try fm.contentsOfDirectory(at: notices, includingPropertiesForKeys: nil) {
          try fm.copyItem(at: item, to: made.appendingPathComponent(item.lastPathComponent))
        }
        try Data(contents.utf8).write(to: made.appendingPathComponent(record))
        if fm.fileExists(atPath: root.path) { _ = try fm.replaceItemAt(root, withItemAt: made) } else { try fm.moveItem(at: made, to: root) }
        FileHandle.standardError.write(Data("READY_D3DMETAL installed \(version) from \(archive.url.host ?? archive.url.path)\n".utf8))
        return
      } catch {
        FileHandle.standardError.write(Data("READY_D3DMETAL \(archive.url.absoluteString): \(error)\n".utf8))
        failure = error
      }
    }
    throw failure
  }

  /// D3DMetal's part of the archive, in the layout Wine gets.
  private static func unpack(_ archive: URL, in folder: URL) throws -> URL {
    let fm = FileManager.default, all = folder.appendingPathComponent("all"), made = folder.appendingPathComponent("D3DMetal", isDirectory: true)
    for part in ["all", "D3DMetal/external", "D3DMetal/" + windows, "D3DMetal/" + unix] {
      try fm.createDirectory(at: folder.appendingPathComponent(part), withIntermediateDirectories: true)
    }
    let tar = Process()
    tar.executableURL = URL(fileURLWithPath: "/usr/bin/tar")
    // It refuses by itself absolute paths, ".." and writing through links.
    tar.arguments = ["-x", "-f", archive.path, "-C", all.path] + [framework, shared, windows, unix].flatMap { ["--include", "*\($0)*"] }
    tar.standardInput = FileHandle.nullDevice
    tar.standardError = FileHandle.nullDevice
    try tar.run()
    tar.waitUntilExit()
    guard tar.terminationStatus == 0,
          let found = fm.enumerator(atPath: all.path)?.lazy.compactMap({ $0 as? String }).first(where: { $0.hasSuffix(shared) }) else {
      throw LauncherError.invalid(loc("Il file scaricato è danneggiato."))
    }
    let source = all.appendingPathComponent(String(found.dropLast(shared.count)), isDirectory: true)
    func take(_ path: String) throws { try fm.moveItem(at: source.appendingPathComponent(path), to: made.appendingPathComponent(path)) }
    // Only what stands on libd3dshared: CrossArchitecture is Apple's x86 translator, for Wines without their own.
    let library = source.appendingPathComponent(shared).resolvingSymlinksInPath()
    for item in try fm.contentsOfDirectory(at: source.appendingPathComponent(unix), includingPropertiesForKeys: nil)
    where item.resolvingSymlinksInPath() == library {
      let name = item.deletingPathExtension().lastPathComponent
      guard fm.fileExists(atPath: source.appendingPathComponent("\(windows)/\(name).dll").path) else { continue }
      try take("\(unix)/\(item.lastPathComponent)")
      try take("\(windows)/\(name).dll")
    }
    try take(framework)
    try take(shared)
    // DLSS on MetalFX, under the name games load (Apple's instructions ask for this copy).
    let upscaler = made.appendingPathComponent(windows + "/nvngx-on-metalfx.dll")
    if fm.fileExists(atPath: upscaler.path) {
      let name = made.appendingPathComponent(windows + "/nvngx.dll"), entry = made.appendingPathComponent(unix + "/nvngx.so")
      for old in [name, entry] { try? fm.removeItem(at: old) }
      try fm.copyItem(at: upscaler, to: name)
      try fm.createSymbolicLink(atPath: entry.path, withDestinationPath: "../../" + shared)
    }
    return made
  }

  static func remove(_ root: URL = folder) throws {
    if FileManager.default.fileExists(atPath: root.path) { try FileManager.default.removeItem(at: root) }
  }

  /// One download, on the thread that asks for it.
  private final class Fetch: NSObject, URLSessionDownloadDelegate, @unchecked Sendable {
    private let size: Int64, target: URL, progress: @Sendable (Double) -> Void
    private let ended = DispatchSemaphore(value: 0)
    private var failure: Error? // written before `ended`, read after it

    private init(size: Int64, target: URL, progress: @escaping @Sendable (Double) -> Void) {
      self.size = size
      self.target = target
      self.progress = progress
    }

    static func run(_ archive: Archive, to target: URL, limit: TimeInterval, progress: @escaping @Sendable (Double) -> Void) throws {
      let fetch = Fetch(size: archive.size, target: target, progress: progress)
      let options = URLSessionConfiguration.ephemeral
      options.timeoutIntervalForRequest = 15 // without a single byte
      options.timeoutIntervalForResource = limit
      let session = URLSession(configuration: options, delegate: fetch, delegateQueue: nil)
      defer { session.invalidateAndCancel() }
      session.downloadTask(with: archive.url).resume()
      fetch.ended.wait()
      if let failure = fetch.failure { throw failure }
    }

    func urlSession(_ session: URLSession, downloadTask: URLSessionDownloadTask, didWriteData bytesWritten: Int64,
                    totalBytesWritten: Int64, totalBytesExpectedToWrite: Int64) {
      guard totalBytesWritten > size else { return progress(Double(totalBytesWritten) / Double(size)) }
      failure = LauncherError.invalid(loc("Il file scaricato è danneggiato."))
      downloadTask.cancel()
    }

    func urlSession(_ session: URLSession, downloadTask: URLSessionDownloadTask, didFinishDownloadingTo location: URL) {
      do {
        if let answer = downloadTask.response as? HTTPURLResponse, answer.statusCode != 200 { throw LauncherError.failed("HTTP \(answer.statusCode)") }
        try FileManager.default.moveItem(at: location, to: target)
      } catch { failure = error }
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
      if failure == nil { failure = error }
      ended.signal()
    }
  }
}

/// The installation, from Ready's setup or from Settings. It goes on when its page is closed.
@MainActor final class D3DMetalInstallation {
  static let shared = D3DMetalInstallation()
  /// `unavailable`: this copy of Ready cannot draw Windows games on the Apple GPU, with or without it.
  enum State: Equatable { case unavailable, absent, installing(Double), installed, declined }

  private let usable: Bool, installed: () -> Bool
  private let install: @Sendable (_ notices: URL, _ progress: @escaping @Sendable (Double) -> Void) throws -> Void
  private var progress: Double?
  /// Of the last attempt.
  private(set) var failure: Error?
  /// When the download last got further (CACurrentMediaTime).
  private(set) var moved = 0.0
  var onChange: (() -> Void)?

  init(usable: Bool = EngineRendererChoice.kosmicKrisp, installed: @escaping () -> Bool = { D3DMetalToolkit.isInstalled() },
       install: @escaping @Sendable (URL, @escaping @Sendable (Double) -> Void) throws -> Void = {
         try D3DMetalToolkit.install(notices: $0, progress: $1)
       }) {
    self.usable = usable
    self.installed = installed
    self.install = install
  }

  var state: State {
    if !usable { return .unavailable }
    if let progress { return .installing(progress) }
    return installed() ? .installed : D3DMetalToolkit.declined ? .declined : .absent
  }

  func start(notices: URL) {
    guard usable, progress == nil else { return }
    D3DMetalToolkit.declined = false
    failure = nil
    advance(0)
    let install = install
    Task {
      let result = await Task.detached(priority: .userInitiated) {
        Result { try install(notices) { part in Task { @MainActor [weak self] in if self?.progress != nil { self?.advance(part) } } } }
      }.value
      progress = nil
      if case .failure(let error) = result { failure = error }
      onChange?()
    }
  }

  private func advance(_ part: Double) {
    if let progress, part >= progress, part < progress + 0.01 { return } // less: the next server starts again
    progress = part
    moved = CACurrentMediaTime()
    onChange?()
  }
}

// MARK: - Impostazioni › Toolkit Apple

@MainActor final class D3DMetalSettingsView: NSView, ReadyDialogContentSizing {
  typealias State = D3DMetalInstallation.State

  var maximumViewportHeight: CGFloat { 420 }
  var onInstall: (() -> Void)?
  var onRemove: (() -> Void)?
  var onTerms: (() -> Void)?

  private let card = MetalCard(), actions = MetalCard()
  private let title = NSTextField(labelWithString: "D3DMetal"), badge = MetalStatusBadge(text: "")
  private let text = NSTextField(wrappingLabelWithString: ""), terms = NSTextField(wrappingLabelWithString: "")
  private var mainButton: PopupButton!, termsButton: PopupButton!
  var state: State { didSet { if state != oldValue { refresh() } } }

  init(state: State) {
    self.state = state
    super.init(frame: NSRect(x: 0, y: 0, width: 680, height: 300))
    title.font = .systemFont(ofSize: 15, weight: .bold)
    title.textColor = .white
    text.font = .systemFont(ofSize: 12)
    text.textColor = NSColor(white: 0.88, alpha: 1)
    terms.stringValue = loc("D3DMetal è di Apple. La sua licenza lo destina allo sviluppo, alla prova e alla valutazione dei giochi, e usandolo la accetti. Ready controlla che i file siano quelli originali e non li modifica.")
    terms.font = .systemFont(ofSize: 11)
    terms.textColor = ReadyControlStyle.note
    for view in [title, badge, text, terms] as [NSView] { card.addSubview(view) }
    addSubview(card)
    mainButton = PopupButton(title: "", style: .primary, target: self, action: #selector(mainClicked))
    termsButton = PopupButton(title: loc("Licenza di Apple"), style: .normal, target: self, action: #selector(termsClicked))
    actions.addSubview(mainButton)
    actions.addSubview(termsButton)
    addSubview(actions)
    refresh()
  }
  required init?(coder: NSCoder) { fatalError("init(coder:) not implemented") }
  override var isFlipped: Bool { true }

  private func refresh() {
    let use = loc("I giochi Direct3D 11 e 12 a 64 bit usano D3DMetal quando girano sulla GPU Apple con Wine ARM64. Puoi scegliere un altro renderer nelle opzioni di ogni gioco.")
    switch state {
    case .unavailable:
      badge.update(text: loc("Non disponibile"))
      text.stringValue = loc("Questa copia di Ready non può disegnare i giochi Windows sulla GPU Apple. Collega una GPU esterna o installa una versione completa.")
    case .absent:
      badge.update(text: loc("○ Non ancora installato"))
      text.stringValue = loc("Ready lo installa da solo all’avvio. Sono circa 30 MB. Puoi anche farlo ora.")
    case .installing(let part):
      badge.update(text: loc("Download · %1$@ %", "\(Int(part * 100))"))
      text.stringValue = use
    case .installed:
      badge.update(text: loc("● Versione %1$@", D3DMetalToolkit.version))
      text.stringValue = use
    case .declined:
      badge.update(text: loc("○ Rimosso"))
      text.stringValue = loc("Lo hai rimosso, quindi Ready non lo scarica più. I giochi usano KosmicKrisp.")
    }
    switch state {
    case .unavailable, .installing: mainButton.isEnabled = false
    case .absent, .installed, .declined: mainButton.isEnabled = true
    }
    mainButton.title = state == .installed ? loc("Rimuovi") : loc("Installa ora")
    mainButton.buttonStyle = state == .installed ? .normal : .primary
    needsLayout = true
  }

  @objc private func mainClicked() { state == .installed ? onRemove?() : onInstall?() }
  @objc private func termsClicked() { onTerms?() }

  override func layout() {
    super.layout()
    let width = bounds.width, line = width - 32
    title.frame = NSRect(x: 16, y: 14, width: 260, height: 22)
    badge.frame = NSRect(x: width - 16 - badge.fittingWidth, y: 14, width: badge.fittingWidth, height: 22)
    func height(_ field: NSTextField) -> CGFloat { ceil(field.sizeThatFits(NSSize(width: line, height: .greatestFiniteMagnitude)).height) }
    text.frame = NSRect(x: 16, y: 46, width: line, height: height(text))
    terms.frame = NSRect(x: 16, y: text.frame.maxY + 10, width: line, height: height(terms))
    card.frame = NSRect(x: 0, y: 0, width: width, height: terms.frame.maxY + 16)
    actions.frame = NSRect(x: 0, y: card.frame.maxY + 12, width: width, height: 62)
    mainButton.frame = NSRect(x: 16, y: 14, width: 200, height: 34)
    termsButton.frame = NSRect(x: 226, y: 14, width: 200, height: 34)
    let total = actions.frame.maxY + 8
    if abs(total - frame.height) > 1 {
      super.setFrameSize(NSSize(width: width, height: total))
      NotificationCenter.default.post(name: .readyDialogContentLayoutChanged, object: self)
    }
  }
}

extension AppDelegate {
  @MainActor func d3dMetalSettings() {
    let installation = D3DMetalInstallation.shared, notices = D3DMetalToolkit.notices(in: project)
    let view = D3DMetalSettingsView(state: installation.state)
    let show = { [weak self, weak view] in
      guard let view else { return }
      if case .installing = view.state, let error = installation.failure {
        self?.showError(LauncherError.unavailable(loc("Non riesco a installare D3DMetal.") + " " + locError(error)))
      }
      view.state = installation.state
      self?.displayLibraryProbe?.scheduleLibraryRefresh() // a card's monitor draws this page from its contents
    }
    installation.onChange = show
    view.onInstall = { [weak self] in
      self?.pages.showNotice(nil)
      installation.start(notices: notices)
    }
    view.onRemove = { [weak self] in
      guard let self else { return }
      guard !self.maintenanceInProgress, self.session?.running != true, self.pendingLaunch == nil else {
        self.showError(LauncherError.unavailable(loc("Chiudi il gioco prima di rimuovere D3DMetal.")))
        return
      }
      do {
        try D3DMetalToolkit.remove()
        D3DMetalToolkit.declined = true
        self.pages.showNotice(nil)
      } catch { self.showError(error) }
      show()
    }
    view.onTerms = { NSWorkspace.shared.open(notices.appendingPathComponent("License.rtf")) }
    presentDialog(
      title: loc("Toolkit Apple"),
      message: loc("Direct3D 11 e 12 sulla GPU Apple con il D3DMetal del Game Porting Toolkit."),
      content: view, actions: [.init(loc("Chiudi"), role: .cancel)]) { _ in }
  }
}
