// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
import ReadySystemSensors
import Security
import ServiceManagement

enum ReadyHelperCheck: Equatable, Sendable {
  case ready
  case approval
  case failure(String)

  var isReady: Bool { self == .ready }
  var message: String {
    switch self {
    case .ready: return loc("Helper attivo per sensori, audio e Wi-Fi.")
    case .approval: return loc("Consenti l’helper in Impostazioni di Sistema › Generali › Elementi di login.")
    case .failure(let reason): return reason
    }
  }
}

/// Service Management can report an enabled daemon that is no longer
/// reachable or that predates the current XPC interface.
@MainActor final class ReadyStartupHelper {
  enum Registration: Equatable, Sendable {
    case absent, approval, enabled(String), failure(String)
  }
  typealias RegistrationCheck = @Sendable (_ install: Bool, _ replace: Bool) async -> Registration
  typealias Probe = @MainActor (_ team: String) async -> String?
  private let registration: RegistrationCheck
  private let probe: Probe
  private var active: Task<ReadyHelperCheck, Never>?

  init(registration: @escaping RegistrationCheck = { install, replace in
    await ReadyStartupHelper.systemRegistration(install: install, replace: replace)
  }, probe: @escaping Probe = { team in
    await ReadyHelperConnection().version(team: team)
  }) {
    self.registration = registration
    self.probe = probe
  }

  func check(installIfMissing: Bool, completion: @escaping (ReadyHelperCheck) -> Void) {
    // A user-triggered repair must not be swallowed by a passive status poll.
    let previous = active
    let task = Task { [self] in
      if let previous {
        let last = await previous.value
        if !installIfMissing || last.isReady { return last }
      }
      return await verify(install: installIfMissing)
    }
    active = task
    Task { [self] in
      let result = await task.value
      if active == task { active = nil }
      completion(result)
    }
  }

  func verify(install: Bool) async -> ReadyHelperCheck {
    for replacing in [false, true] {
      let check = registration
      let result = await Task.detached(priority: .userInitiated) { await check(install, replacing) }.value
      switch result {
      case .absent: return .failure(loc("L’helper di Ready non è installato (Prestazioni › Installa helper)."))
      case .approval: return .approval
      case .failure(let reason): return .failure(reason)
      case .enabled(let team):
        // launchd may still be starting the service or retiring the old
        // process. Use a fresh connection after an interrupted handshake.
        var answer = await probe(team)
        if answer == nil || (replacing && answer != ReadySensorsHelperService.version) {
          try? await Task.sleep(nanoseconds: 350_000_000)
          answer = await probe(team)
        }
        guard let version = answer else { return .failure(loc("L’helper di Ready non risponde.")) }
        if version == ReadySensorsHelperService.version {
          NSLog("Ready: signed helper responded, protocol %@", version)
          return .ready
        }
        // Only a signed helper that answered with a different version can
        // trigger a single re-registration. Never undo an approval decision.
      }
      if !install { break }
    }
    return .failure(loc("La versione dell’helper non corrisponde a Ready. Riprova l’installazione."))
  }

  nonisolated private static func systemRegistration(install: Bool, replace: Bool) async -> Registration {
    let service = SMAppService.daemon(plistName: ReadySensorsHelperService.plistName)
    guard let team = ReadySensorsHelperService.ownTeamIdentifier(), !team.isEmpty,
          validBundle(Bundle.main.bundleURL, team: team) else {
      return .failure(loc("Ready richiede una firma del team e un helper valido nel pacchetto."))
    }
    do {
      if install {
        if replace && service.status == .enabled {
          // The synchronous API can return while the old job is still
          // retiring. Only the completion-based API permits re-registration.
          try await service.unregister()
        }
        if service.status == .notRegistered || service.status == .notFound {
          do { try service.register() }
          catch let error as NSError where replace && error.domain == "SMAppServiceErrorDomain" && error.code == 1 {
            // macOS may still be updating the background-item record.
            // Never unregister again or override a pending approval.
            try await Task.sleep(nanoseconds:750_000_000)
            if service.status == .notRegistered || service.status == .notFound { try service.register() }
          }
        }
      }
    } catch {
      switch service.status {
      case .requiresApproval: return .approval
      case .enabled where !replace: return .enabled(team)
      default: return .failure(loc("Helper non disponibile. %1$@", locError(error)))
      }
    }
    switch service.status {
    case .enabled: return .enabled(team)
    case .requiresApproval: return .approval
    case .notRegistered, .notFound: return .absent
    @unknown default: return .failure(loc("Stato sconosciuto"))
    }
  }

  nonisolated static func validBundle(_ bundle: URL, team: String) -> Bool {
    let service = ReadySensorsHelperService.self
    let contents = bundle.resolvingSymlinksInPath().appendingPathComponent("Contents", isDirectory: true)
    let helper = contents.appendingPathComponent("MacOS/ReadySensorsHelper")
    let plist = contents.appendingPathComponent("Library/LaunchDaemons/" + service.plistName)
    guard helper.resolvingSymlinksInPath() == helper.standardizedFileURL,
          plist.resolvingSymlinksInPath() == plist.standardizedFileURL,
          FileManager.default.isExecutableFile(atPath: helper.path),
          let data = try? Data(contentsOf: plist),
          let metadata = try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any],
          metadata["Label"] as? String == service.machServiceName,
          metadata["BundleProgram"] as? String == "Contents/MacOS/ReadySensorsHelper",
          (metadata["MachServices"] as? [String: Bool])?[service.machServiceName] == true else { return false }
    var code: SecStaticCode?
    var requirement: SecRequirement?
    let constraint = service.requirement(identifier: service.helperIdentifier, team: team)
    guard SecStaticCodeCreateWithPath(helper as CFURL, [], &code) == errSecSuccess, let code,
          SecRequirementCreateWithString(constraint as CFString, [], &requirement) == errSecSuccess,
          let requirement else { return false }
    return SecStaticCodeCheckValidity(code, [], requirement) == errSecSuccess
  }
}

@MainActor private final class ReadyHelperConnection {
  private var pending: CheckedContinuation<String?, Never>?
  private var connection: NSXPCConnection?
  private var timeout: DispatchWorkItem?

  func version(team: String) async -> String? {
    await withCheckedContinuation { reply in
      pending = reply
      let service = ReadySensorsHelperService.self
      let channel = NSXPCConnection(machServiceName: service.machServiceName, options: .privileged)
      connection = channel
      channel.remoteObjectInterface = NSXPCInterface(with: ReadySensorsHelperProtocol.self)
      channel.setCodeSigningRequirement(service.requirement(identifier: service.helperIdentifier, team: team))
      let expired = DispatchWorkItem { [weak self] in self?.finish(nil) }
      timeout = expired
      DispatchQueue.main.asyncAfter(deadline: .now() + 6, execute: expired)
      channel.resume()
      guard let helper = channel.remoteObjectProxyWithErrorHandler({ _ in
        DispatchQueue.main.async { self.finish(nil) }
      }) as? ReadySensorsHelperProtocol else { finish(nil); return }
      helper.version { version in DispatchQueue.main.async { self.finish(version) } }
    }
  }

  private func finish(_ version: String?) {
    guard let reply = pending else { return }
    pending = nil
    timeout?.cancel()
    timeout = nil
    connection?.invalidate()
    connection = nil
    reply.resume(returning: version)
  }
}
