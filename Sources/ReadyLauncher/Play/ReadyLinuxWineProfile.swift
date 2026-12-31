// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Darwin
import Foundation
import LauncherCore

/// A filename does not establish a publisher's EAC version or Linux support.
/// Remember the user's choice only for this profile, edition and launcher.
enum ReadyWineBackendChoice: String, CaseIterable {
  case darwin, linuxV1

  var title: String { self == .darwin ? loc("Wine ARM64 · Darwin") : loc("Wine Linux x64 · EAC v1") }
  var detail: String {
    self == .darwin ? loc("Percorso standard di Ready con FEX.") :
      loc("Sperimentale. Solo per i giochi con supporto EAC Linux v1 abilitato dall’editore.")
  }

  private static func key(_ profile: UUID, _ game: Game, _ variant: GameVariant) -> String? {
    guard ReadyLinuxWineProfile.applies(to: game, variant: variant),
          let sha = variant.antiCheat?.linuxX64LauncherSHA256,
          ReadyLinuxWineProfile.validDigest(sha) else { return nil }
    return "ready.wine.profile." + profile.uuidString + "." +
      SafePath.key([game.store.rawValue, game.storeID, game.id, variant.id, sha].joined(separator: "\u{0}"))
  }

  static func load(_ profile: UUID, _ game: Game, _ variant: GameVariant,
                   defaults: UserDefaults = .standard) -> Self? {
    guard let key = key(profile, game, variant), let raw = defaults.string(forKey: key) else { return nil }
    return Self(rawValue: raw)
  }

  // The preference follows the same verified game, variant and profile
  // as the Wine selection. Missing or invalid preferences keep VSync on.
  static func vsyncEnabled(_ profile: UUID, _ game: Game, _ variant: GameVariant,
                           defaults: UserDefaults = .standard) -> Bool {
    guard let key = key(profile, game, variant) else { return true }
    return defaults.string(forKey: key + ".vsync") != "off"
  }

  static func saveVSync(_ enabled: Bool, _ profile: UUID, _ game: Game, _ variant: GameVariant,
                        defaults: UserDefaults = .standard) {
    guard let key = key(profile, game, variant) else { return }
    if enabled { defaults.removeObject(forKey: key + ".vsync") }
    else { defaults.set("off", forKey: key + ".vsync") }
  }

  static func canChoose(_ profile: UUID, _ game: Game, _ variant: GameVariant) -> Bool {
    key(profile, game, variant) != nil
  }

  func save(_ profile: UUID, _ game: Game, _ variant: GameVariant, defaults: UserDefaults = .standard) {
    guard let key = Self.key(profile, game, variant) else { return }
    defaults.set(rawValue, forKey: key)
  }
}

struct ReadyLinuxDisplayMode: Equatable {
  let width: UInt32
  let height: UInt32
  let refreshHz: UInt32
}

struct ReadyLinuxWineProfile {
  struct Launch {
    let program: URL
    let arguments: [String]
    let environment: [String: String]
  }

  private struct Receipt: Decodable {
    struct Driver: Decodable { let abi: Int; let target: String; let sha256: String }
    struct Module: Decodable { let signedSHA256: String }
    struct Mono: Decodable { let version: String }
    struct PrefixGraphics: Decodable { let version: Int; let sha256: String }
    let profile: String
    let hostSHA256: String
    let residentVulkan: Driver?
    let residentModule: Module?
    let residentApple: Module?
    let wineMono: Mono?
    let prefixGraphics: PrefixGraphics?
  }

  let generation: UUID
  let displayMode: ReadyLinuxDisplayMode?
  let host: URL
  let hostDigest: String
  let residentHost: URL?
  var runsInProcess: Bool { residentHost != nil }
  var usesResidentVulkan: Bool { runsInProcess && displayMode != nil }
  var usesResidentApple: Bool { runsInProcess && displayMode == nil }
  var prefixKind: LinuxWinePrefix { usesResidentVulkan ? .vulkan : .apple }
  let protectedImage: URL
  let protectedDigest: String
  let installation: URL
  private let hostWorkingDirectory: URL
  private let workingDirectory: String
  private let executable: String
  private let runtime: URL
  private let prefixGraphics: Bool
  private let store: Store
  private let appID: String

  /// It comes with the app or it does not: asked once, not at every press of Play.
  static let isPackaged = FileManager.default.fileExists(atPath: Bundle.main.bundleURL
    .appendingPathComponent("Contents/Resources/ReadySupport/LinuxWine").path)

  static func configuredPrefix(vulkan: Bool, bundle: Bundle = .main) throws -> LinuxWinePrefix {
    let file = bundle.bundleURL.appendingPathComponent("Contents/Resources/ReadySupport/LinuxWine/runtime.json")
    guard let receipt = try? JSONDecoder().decode(Receipt.self, from: Data(contentsOf: file)),
          receipt.profile == "ready-linux-x64-eac-v1" else {
      throw LauncherError.unavailable(loc("Il runtime Wine Linux non è disponibile."))
    }
    guard !vulkan || receipt.residentVulkan != nil else {
      throw LauncherError.unavailable(loc("Il runtime Vulkan Linux residente è incompleto."))
    }
    return vulkan ? .vulkan : .apple
  }

  /// What the packaged runtime draws with. A launch checks every file again.
  static func packagedRenderers(bundle: Bundle = .main) -> Set<EngineRenderer> {
    let file = bundle.bundleURL.appendingPathComponent("Contents/Resources/ReadySupport/LinuxWine/runtime.json")
    guard let data = try? Data(contentsOf: file), let receipt = try? JSONDecoder().decode(Receipt.self, from: data),
          receipt.profile == "ready-linux-x64-eac-v1" else { return [] }
    return receipt.residentVulkan == nil || receipt.residentModule == nil ? [.dxmt] : [.vulkan, .dxmt]
  }

  static func applies(to game: Game, variant: GameVariant) -> Bool {
    guard variant.platform == .windows, variant.installed, game.store == .epic || game.store == .steam,
          let scan = variant.antiCheat else { return false }
    return scan.providers.contains(.easyAntiCheat) && scan.linuxX64Launcher != nil
  }

  static func select(game: Game, variant: GameVariant, generation: UUID,
                     mode: ReadyLinuxDisplayMode?, bundle: Bundle = .main) throws -> Self? {
    guard applies(to: game, variant: variant) else { return nil }
    guard let relative = variant.antiCheat?.linuxX64Launcher,
          !relative.hasPrefix("/"), !relative.contains("\\"), !relative.contains(":"),
          !relative.split(separator: "/").contains(".."),
          let digest = variant.antiCheat?.linuxX64LauncherSHA256, validDigest(digest) else {
      throw LauncherError.unavailable(loc("Verifica l’installazione per confermare il launcher EAC originale."))
    }
    let installation = try canonical(variant.installationDirectory())
    let image = installation.appendingPathComponent(relative)
    guard try canonical(image).path == image.path, image.path.hasPrefix(installation.path + "/") else {
      throw LauncherError.invalid(loc("Il launcher EAC originale non è nella cartella verificata."))
    }
    let binary = try Data(contentsOf: image, options: .mappedIfSafe)
    guard try ArchitectureProbe.inspect(binary) == .x86_64 else {
      throw LauncherError.invalid(loc("Il launcher EAC originale per Windows x64 non è disponibile."))
    }
    let declared = try canonical(URL(fileURLWithPath: variant.executable ?? ""))
    guard declared == image else {
      throw LauncherError.invalid(loc("Il launcher EAC non corrisponde alla variante verificata dallo store."))
    }
    let cwd = try canonical(variant.workingDirectory.map { URL(fileURLWithPath: $0) } ?? image.deletingLastPathComponent())
    var directory: ObjCBool = false
    let fm = FileManager.default
    guard cwd.path == installation.path || cwd.path.hasPrefix(installation.path + "/"),
          fm.fileExists(atPath: cwd.path, isDirectory: &directory), directory.boolValue else {
      throw LauncherError.invalid(loc("La cartella di avvio è esterna all’installazione."))
    }
    let contents = try canonical(bundle.bundleURL).appendingPathComponent("Contents", isDirectory: true)
    let runtime = contents.appendingPathComponent("Resources/ReadySupport/LinuxWine", isDirectory: true)
    let host = contents.appendingPathComponent("Helpers/ReadyLinuxGuestHost")
    let receiptFile = runtime.appendingPathComponent("runtime.json")
    let components = ["rootfs/usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2", "wine/bin/wine", "wine/bin/wineserver",
                      "wine/lib/wine/x86_64-unix/nptunix.so", "windows/d3d11.dll", "windows/dxgi.dll",
                      "graphics/bin/virgl_test_server", "graphics/libexec/virgl_render_server",
                      "graphics/dxmt-native.framework/Versions/A/dxmt-native"]
    guard let receipt = try? JSONDecoder().decode(Receipt.self, from: Data(contentsOf: receiptFile)),
          receipt.profile == "ready-linux-x64-eac-v1", validDigest(receipt.hostSHA256),
          fm.isExecutableFile(atPath: host.path), host.resolvingSymlinksInPath() == host,
          try NativeBinaryProbe.inspect(host) == .arm64,
          components.allSatisfy({ fm.isReadableFile(atPath: runtime.appendingPathComponent($0).path) }) else {
      throw LauncherError.unavailable(loc("Per questo gioco EAC serve il runtime Wine Linux x64 con grafica Direct3D 11 di Ready."))
    }
    if ArchitectureProbe.requiresX64CLR(binary) {
      guard let version = receipt.wineMono?.version, ["10.4.1", "11.3.0"].contains(version) else {
        throw LauncherError.unavailable(loc("Il launcher dello store richiede Wine Mono per Linux x64."))
      }
      let mono = runtime.appendingPathComponent("wine/share/wine/mono/wine-mono-\(version)")
      guard
            ["bin/libmono-2.0-x86_64.dll", "lib/mono/4.5/mscorlib.dll"].allSatisfy({
              fm.isReadableFile(atPath: mono.appendingPathComponent($0).path)
            }), fm.isReadableFile(atPath: runtime.appendingPathComponent("wine/lib/wine/x86_64-windows/mscoree.dll").path) else {
        throw LauncherError.unavailable(loc("Il launcher dello store richiede .NET. Aggiorna Ready a una build con Wine Mono per Linux x64."))
      }
    }
    if let tool = receipt.prefixGraphics {
      let file = runtime.appendingPathComponent("wine/share/ready/graphics.exe")
      guard tool.version == 1, validDigest(tool.sha256), try canonical(file) == file,
            let contents = try? Data(contentsOf: file),
            SHA256.hash(data: contents).map({ String(format: "%02x", $0) }).joined() == tool.sha256 else {
        throw LauncherError.invalid(loc("Il programma di configurazione grafica di Wine Linux non è valido."))
      }
    }
    let path = "/mnt/ready-game/" + relative
    var residentHost: URL?
    if mode != nil {
      let owner = contents.appendingPathComponent("MacOS/ReadyEngine")
      let module = contents.appendingPathComponent("Frameworks/libReadyLinuxResident.dylib")
      let library = runtime.appendingPathComponent("vulkan/libvulkan.so.1")
      guard let driver = receipt.residentVulkan,
            driver.abi == 2, driver.target == "x86_64-linux", validDigest(driver.sha256),
            let native = receipt.residentModule, validDigest(native.signedSHA256),
            owner.resolvingSymlinksInPath() == owner, module.resolvingSymlinksInPath() == module,
            library.resolvingSymlinksInPath() == library, fm.isExecutableFile(atPath: owner.path),
            fm.isReadableFile(atPath: module.path), fm.isReadableFile(atPath: library.path) else {
        throw LauncherError.unavailable(loc("Il runtime Vulkan Linux residente è incompleto."))
      }
      residentHost = owner
    } else if mode == nil, let apple = receipt.residentApple {
      let owner = contents.appendingPathComponent("MacOS/ReadyEngine")
      let frameworks = contents.appendingPathComponent("Frameworks")
      let modules = ["libReadyResidentDisplay.dylib", "libReadyLinuxResident.dylib", "libReadyLinuxApple.dylib"]
      guard validDigest(apple.signedSHA256), let native = receipt.residentModule, validDigest(native.signedSHA256),
            owner.resolvingSymlinksInPath() == owner, fm.isExecutableFile(atPath: owner.path),
            modules.allSatisfy({ name in
              let file = frameworks.appendingPathComponent(name)
              return file.resolvingSymlinksInPath() == file && fm.isReadableFile(atPath: file.path)
            }) else {
        throw LauncherError.unavailable(loc("Il runtime Apple di Wine Linux residente è incompleto."))
      }
      residentHost = owner
    }
    return Self(generation: generation, displayMode: mode, host: host, hostDigest: receipt.hostSHA256,
                residentHost: residentHost,
                protectedImage: image, protectedDigest: digest, installation: installation,
                hostWorkingDirectory: cwd,
                workingDirectory: "/mnt/ready-game" + String(cwd.path.dropFirst(installation.path.count)),
                executable: path, runtime: runtime,
                prefixGraphics: receipt.prefixGraphics != nil, store: game.store, appID: game.storeID)
  }

  func residentRequest(paths: LauncherPaths, profile: UUID, sockets: URL,
                       arguments: [String], ownership: Data?, vsync: Bool = true) throws -> Data {
    guard runsInProcess, !arguments.contains(where: { $0.utf8.contains(0) }) else {
      throw LauncherError.invalid(loc("Richiesta di avvio Linux residente non valida."))
    }
    let home = try home(paths: paths, profile: profile)
    let locks = paths.root.resolvingSymlinksInPath().appendingPathComponent("InstallLocks")
    try SafePath.requireDirectoryChain("InstallLocks", under: paths.root.resolvingSymlinksInPath())
    try FileManager.default.createDirectory(at: locks, withIntermediateDirectories: true,
                                             attributes: [.posixPermissions: 0o700])
    var values = arguments
    if let ownership {
      try AtomicFile.writePrivate(ownership, to: sockets.appendingPathComponent("epic-ownership.ovt"))
      values.append("-epicovt=Z:\\run\\obelisk\\epic-ownership.ovt")
    }
    var payload: [String: Any] = [
      "version": 1, "store": store.rawValue, "appID": appID,
      "vsync": !usesResidentVulkan || vsync,
      "generation": generation.uuidString, "installation": installation.path,
      "image": protectedImage.path, "imageSHA256": protectedDigest, "workingDirectory": hostWorkingDirectory.path,
      "home": home.path, "sockets": try Self.canonical(sockets).path,
      "lockRoot": try Self.canonical(locks).path, "arguments": values,
    ]
    if let drive = try gameDrive(home: home, mount: .resident) {
      payload["gameDrive"] = drive
    }
    let data = try JSONSerialization.data(withJSONObject: payload)
    guard data.count <= 1024 * 1024 else { throw LauncherError.invalid(loc("Richiesta di avvio Linux troppo grande.")) }
    return data
  }

  fileprivate static func validDigest(_ value: String) -> Bool {
    value.utf8.count == 64 && value.utf8.allSatisfy { (48...57).contains($0) || (97...102).contains($0) }
  }

  private static func canonical(_ path: URL) throws -> URL {
    guard let resolved = realpath(path.path, nil) else {
      throw LauncherError.unavailable(loc("Il file o la cartella del profilo Linux non è disponibile."))
    }
    defer { free(resolved) }
    return URL(fileURLWithPath: String(cString: resolved))
  }

  private func home(paths: LauncherPaths, profile: UUID) throws -> URL {
    let root = paths.root.resolvingSymlinksInPath()
    let relative = LinuxWinePrefix.home(profile: profile, store: store, appID: appID)
    let path = root.appendingPathComponent(relative, isDirectory: true)
    try SafePath.requireDirectoryChain(relative, under: root)
    try FileManager.default.createDirectory(at: path, withIntermediateDirectories: true,
                                            attributes: [.posixPermissions: 0o700])
    try SafePath.requireDirectoryChain(relative, under: root)
    var status = stat()
    guard lstat(path.path, &status) == 0, (status.st_mode & S_IFMT) == S_IFDIR,
          status.st_uid == geteuid(), status.st_mode & 0o077 == 0 else {
      throw LauncherError.invalid(loc("La cartella del profilo Linux deve essere privata e di proprietà dell’utente."))
    }
    // Foundation can shorten /private/tmp back to /tmp. The native lease
    // and WSD endpoints compare the exact result of realpath(3).
    return try Self.canonical(path)
  }

  /// Before the store's saves are compared with this prefix.
  func adoptUserFiles(paths: LauncherPaths, profile: UUID) throws {
    // A save linked to the cloud says that this prefix was in use: what is missing comes from the cloud, and an older
    // copy from the other renderer would pass for a newer save.
    guard !GameCloudSyncStore.isLinked(root: paths.root, profile: profile, store: store, appID: appID, prefix: prefixKind) else { return }
    try Self.adoptUserFiles(home: home(paths: paths, profile: profile), prefix: prefixKind)
  }

  /// The renderer on the Mac's GPU whose prefix a title used last. Wine writes the registry at the end of a session.
  static func lastRenderer(home: URL) -> EngineRenderer? {
    func used(_ prefix: LinuxWinePrefix) -> Date? {
      ["user.reg", "system.reg"].compactMap {
        (try? FileManager.default.attributesOfItem(atPath: home.appendingPathComponent(prefix.rawValue + "/" + $0).path))?[.modificationDate] as? Date
      }.max()
    }
    guard let apple = used(.apple) else { return used(.vulkan) == nil ? nil : .vulkan }
    return used(.vulkan).map { $0 >= apple } == true ? .vulkan : .dxmt
  }

  /// The two renderers have a prefix each. The first launch with the other one brings the user's folder along
  /// (settings and saves), before Wine makes the rest; afterwards each prefix keeps its own.
  static func adoptUserFiles(home: URL, prefix: LinuxWinePrefix) throws {
    let fm = FileManager.default
    func drive(_ one: LinuxWinePrefix) -> URL { home.appendingPathComponent(one.rawValue + "/drive_c", isDirectory: true) }
    let source = drive(prefix == .vulkan ? .apple : .vulkan).appendingPathComponent("users", isDirectory: true), target = drive(prefix)
    guard !fm.fileExists(atPath: target.path), fm.fileExists(atPath: source.path) else { return }
    try SafePath.requireDirectoryChain(prefix.rawValue + "/drive_c", under: home)
    try fm.createDirectory(at: target.deletingLastPathComponent(), withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    // Whole or not at all: a copy that stops half way must not pass for the prefix's own files.
    let partial = target.deletingLastPathComponent().appendingPathComponent(".ready-drive-" + UUID().uuidString, isDirectory: true)
    do {
      try fm.createDirectory(at: partial, withIntermediateDirectories: false)
      try fm.copyItem(at: source, to: partial.appendingPathComponent("users", isDirectory: true))
      try fm.moveItem(at: partial, to: target)
    } catch {
      try? fm.removeItem(at: partial)
      throw error
    }
  }

  private func gameDrive(home: URL, mount: LinuxWineGameDrive.Mount) throws -> String? {
    try LinuxWineGameDrive.prepare(home: home, prefix: prefixKind, mount: mount,
                                  installation: installation,
                                  guestRoot: runtime.appendingPathComponent("rootfs", isDirectory: true))
  }

  func steamPrefix(paths: LauncherPaths, profile: UUID) throws -> URL {
    guard store == .steam, runsInProcess else {
      throw LauncherError.invalid(loc("Per Steam serve un proprietario Wine Linux residente."))
    }
    let parent = try home(paths: paths, profile: profile)
    // The provider starts wineserver before the resident game request.
    _ = try gameDrive(home: parent, mount: .resident)
    let prefix = parent.appendingPathComponent(prefixKind.rawValue, isDirectory: true)
    try SafePath.requireDirectoryChain(prefixKind.rawValue, under: parent)
    try FileManager.default.createDirectory(at: prefix, withIntermediateDirectories: true,
                                           attributes: [.posixPermissions: 0o700])
    try SafePath.requireDirectoryChain(prefixKind.rawValue, under: parent)
    return try Self.canonical(prefix)
  }

  func renderer(sockets: URL) -> Process {
    let folder = runtime.appendingPathComponent("graphics")
    let library = folder.appendingPathComponent("dxmt-native.framework/Versions/A/dxmt-native").path
    let task = Process()
    task.executableURL = folder.appendingPathComponent("bin/virgl_test_server")
    task.currentDirectoryURL = sockets
    task.arguments = ["--no-virgl", "--no-fork", "--socket-path", "vtest.sock"]
    task.environment = [
      "PATH": "/usr/bin:/bin", "RENDER_SERVER_EXEC_PATH": folder.appendingPathComponent("libexec/virgl_render_server").path,
      "NPT_BACKEND": "dxmt", "NPT_D3D11_LIBRARY_PATH": library, "NPT_DXGI_LIBRARY_PATH": library,
    ]
    task.standardInput = FileHandle.nullDevice
    task.standardOutput = FileHandle.nullDevice
    task.standardError = FileHandle.nullDevice
    return task
  }

  func prepare(paths: LauncherPaths, profile: UUID, sockets: URL, session: URL,
               launchArguments: [String], ownership: Data?) throws -> Launch {
    let home = try home(paths: paths, profile: profile)
    let mounts: [(String, URL, Bool)] = [
      ("/home/user", home, false), ("/opt/wine", runtime.appendingPathComponent("wine"), true),
      ("/opt/graphics", runtime.appendingPathComponent("windows"), true),
      ("/mnt/ready-game", installation, true), ("/run/obelisk", sockets, true),
      ("/run/ready-session", session, true),
    ]
    let bind = try mounts.map { guest, host, readOnly in
      let path = host.resolvingSymlinksInPath().path
      guard path.hasPrefix("/"), !path.contains(";"), !path.hasSuffix(":ro") else {
        throw LauncherError.invalid(loc("Il percorso della libreria o del runtime non è rappresentabile nel guest Linux."))
      }
      return guest + "=" + path + (readOnly ? ":ro" : "")
    }.joined(separator: ";")
    // Keep exchange codes out of Darwin argv and the persistent session
    // directory. The private socket directory is removed with the view.
    guard launchArguments.allSatisfy({ !$0.utf8.contains(where: { $0 == 0 || $0 == 10 || $0 == 13 }) }) else {
      throw LauncherError.invalid(loc("Gli argomenti dello store contengono caratteri non supportati."))
    }
    var args = launchArguments
    if let ownership {
      try AtomicFile.writePrivate(ownership, to: session.appendingPathComponent("epic-ownership.ovt"))
      args.append("-epicovt=Z:\\run\\ready-session\\epic-ownership.ovt")
    }
    let lines = args.map { $0 + "\n" }.joined()
    try AtomicFile.writePrivate(Data(lines.utf8), to: sockets.appendingPathComponent("launch-arguments"))
    let share = runtime.appendingPathComponent("wine/share/wine")
    let mono = ["10.4.1", "11.3.0"].contains { version in
      FileManager.default.isReadableFile(atPath: share
        .appendingPathComponent("mono/wine-mono-\(version)/bin/libmono-2.0-x86_64.dll").path)
    }
    let gecko = FileManager.default.isReadableFile(atPath: share
      .appendingPathComponent("gecko/wine-gecko-2.47.4-x86_64/xul.dll").path)
    let addons = "mscoree=\(mono ? "b" : "d");mshtml=\(gecko ? "b" : "d");winemenubuilder.exe=d"
    let guestEnvironment = [
      "HOME": "/home/user", "USER": "user", "LOGNAME": "user", "PATH": "/opt/wine/bin:/usr/bin:/bin",
      // Mirror READY_LINUX_WINE_CTYPE so Wine can open Unicode filenames on either host.
      "LC_CTYPE": "C.UTF-8",
      "WINEPREFIX": "/home/user/prefix", "WINEARCH": "win64", "WINE_HOST_PAGE_SIZE": "16384", "WINEDEBUG": "-all",
      "WINEDLLOVERRIDES": addons,
      "WINE_OBELISK_SOCKET": "/run/obelisk/wsd.sock", "VTEST_SOCKET_NAME": "/run/obelisk/vtest.sock",
      "NPT_DEBUG": "force_vtest",
    ]
    let flags = guestEnvironment.sorted { $0.key < $1.key }.flatMap { ["--env", "\($0.key)=\($0.value)"] }
    let setup = prefixGraphics
      ? #""$wine" /opt/wine/share/ready/graphics.exe apple"#
      : #""$wine" reg add 'HKCU\Software\Wine\Drivers' /v Graphics /t REG_SZ /d obelisk /f >/dev/null"#
    let script = #"""
      set -eu
      wine=/opt/wine/bin/wine
      server=/opt/wine/bin/wineserver
      \#(setup)
      system="$WINEPREFIX/drive_c/windows/system32"
      for dll in d3d11.dll dxgi.dll; do
        temporary=$(mktemp "$system/.ready-graphics.XXXXXX")
        cp "/opt/graphics/$dll" "$temporary"
        mv -f "$temporary" "$system/$dll"
      done
      export WINEDLLOVERRIDES='d3d11,dxgi=n,b;\#(addons)'
      cd "$1"
      shift
      while IFS= read -r argument; do
        set -- "$@" "$argument"
      done < /run/obelisk/launch-arguments
      status=0
      "$wine" "$@" || status=$?
      "$server" -w
      exit "$status"
      """#
    // Keep the DOS volume for Windows APIs. The Wine CLI accepts the original
    // image's absolute guest path without involving a host shell.
    _ = try gameDrive(home: home, mount: .standalone)
    return Launch(program: host, arguments: flags + ["/bin/sh", "-c", script, "ready-linux-game", workingDirectory, executable],
                  environment: ["PATH": "/usr/bin:/bin", "FEXDARWIN_LKD": "1",
                                "FEXDARWIN_ROOT": runtime.appendingPathComponent("rootfs").path,
                                "FEXDARWIN_ROOT_RO": "1", "FEXDARWIN_BIND": bind])
  }
}
