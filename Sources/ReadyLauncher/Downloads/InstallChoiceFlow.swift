// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

/// The store's plan for one edition, asked once for the choice of a library
/// and for the installation that follows it.
@MainActor
final class GameInstallPlan {
  typealias Answer = (info: GameStorageInfo, plan: [String: JSONValue]?, code: String?)
  typealias Source = (Game, GameVariant, @escaping (GameStorageInfo, [String: JSONValue]?, String?) -> Void) -> Void
  /// A store changes its manifests: later than this it is asked again.
  static let lifetime = 600.0

  let gameID: String
  let variantID: String
  private let profile: UUID
  private let began = ProcessInfo.processInfo.systemUptime
  private(set) var answer: Answer?
  private var waiting = [(Answer) -> Void]()

  init(game: Game, variant: GameVariant, profile: UUID, source: Source) {
    gameID = game.id
    variantID = variant.id
    self.profile = profile
    source(game, variant) { [weak self] info, plan, code in
      guard let self, self.answer == nil else { return }
      let answer: Answer = (info, plan, code)
      self.answer = answer
      let waiting = self.waiting
      self.waiting = []
      waiting.forEach { $0(answer) }
    }
  }

  func whenAnswered(_ receive: @escaping (Answer) -> Void) {
    if let answer { receive(answer) } else { waiting.append(receive) }
  }

  /// A refusal is worth another try, a question in flight is not.
  func serves(_ game: Game, _ variant: GameVariant, profile: UUID) -> Bool {
    guard gameID == game.id, variantID == variant.id, self.profile == profile,
          ProcessInfo.processInfo.systemUptime - began < Self.lifetime else { return false }
    return answer.map { $0.code == nil && $0.info.verified && $0.info.status == "available" } ?? true
  }

  /// The bytes that the installation will reserve for it.
  static func bytes(_ info: GameStorageInfo, of store: Store) -> UInt64? {
    let native = store == .epic
      || store == .steam
    return native ? info.requiredBytes : info.installedBytes
  }
}

/// Why the choice is asked again after an answer.
enum InstallChoiceReason: Equatable {
  case full(String), disconnected(String), readOnly(String)

  init?(_ error: Error, library: String) {
    guard let failure = error as? StorageLibraryFailure else { return nil }
    switch failure {
    case .insufficientSpace: self = .full(library)
    case .offline, .notFound, .changedVolume: self = .disconnected(library)
    case .readOnly: self = .readOnly(library)
    default: return nil
    }
  }

  var text: String {
    switch self {
    case .full(let name): return loc("Lo spazio su %1$@ non basta più: scegli un’altra libreria", name)
    case .disconnected(let name): return loc("%1$@ non è più disponibile: scegli un’altra libreria", name)
    case .readOnly(let name): return loc("Non è possibile scrivere su %1$@: scegli un’altra libreria", name)
    }
  }
}

extension AppDelegate {
  @MainActor func connectInstallChoice() {
    canvas.installChoice = installChoice
    installChoice.onChange = { [weak self] returning in
      guard let self else { return }
      self.canvas.installChoiceChanged(returning: returning)
      self.gameDetailView?.installChoiceChanged(returning: returning)
      self.displayLibraryProbe?.scheduleLibraryRefresh()
    }
  }

  /// A merged title is one cover and one page for the editions of two stores.
  @MainActor private func shows(_ id: String?, _ game: Game) -> Bool {
    guard let id else { return false }
    if id == game.id { return true }
    return state.games.first { $0.id == id }.map { GameDeduplication.areMatching($0, game) } ?? false
  }

  /// The surface that shows this game now, with the condition under which it
  /// still does. The page is the one place that can always be opened.
  @MainActor private func installSurface(_ game: Game, opening: Bool) -> (InstallChoice.Surface, String, () -> Bool)? {
    let profile = state.activeProfile
    let allowed: () -> Bool = { [weak self] in
      guard let self else { return false }
      return self.state.activeProfile == profile && !self.maintenanceInProgress && self.session?.running != true
        && self.pendingLaunch == nil && !self.gameCloseActive
        && self.state.games.contains { $0.id == game.id && $0.profileIDs?.contains(profile) != false }
    }
    guard allowed() else { return nil }
    if canvas.section == .library {
      let tab = canvas.libraryTab
      guard let item = canvas.selectedLibraryItem, let id = item.gameID, shows(id, game) else { return page() }
      return (.shelf, id, { [weak self] in
        guard let self, allowed(), self.canvas.section == .library, self.canvas.libraryTab == tab,
              self.canvas.interactionEnabled, let item = self.canvas.selectedLibraryItem else { return false }
        return item.gameID == id && !item.installed && !item.loading && !item.active
      })
    }
    return page()

    func page() -> (InstallChoice.Surface, String, () -> Bool)? {
      if opening, !shows(gameDetailID, game) || gameDetailView?.window == nil { showGameDetails(id: game.id) }
      guard let view = gameDetailView, let id = gameDetailID, shows(id, game), view.window === window else { return nil }
      return (.page, id, { [weak self, weak view] in
        guard let self, let view, allowed() else { return false }
        return self.gameDetailView === view && view.window != nil && view.window === self.window
      })
    }
  }

  /// "Installa": the libraries appear where the button was pressed. `reason`
  /// says why a first answer did not work, and never opens another page.
  @MainActor func chooseLibrary(for game: Game, variant: GameVariant, showDownloads: Bool,
                                reason: InstallChoiceReason? = nil, plan: GameInstallPlan? = nil) {
    let profile = state.activeProfile
    guard let (surface, id, current) = installSurface(game, opening: reason == nil) else {
      if let reason { showError(LauncherError.failed(reason.text)) }
      return
    }
    let request = plan.flatMap { $0.serves(game, variant, profile: profile) ? $0 : nil }
      ?? GameInstallPlan(game: game, variant: variant, profile: profile, source: installPlanSource)
    func size(_ info: GameStorageInfo, answered: Bool) -> InstallChoice.Size {
      GameInstallPlan.bytes(info, of: game.store).map { .bytes($0) } ?? (answered ? .unknown : .asking)
    }
    // What the catalogue knows from an earlier visit, until the store answers.
    let remembered = GameStorageDisplayCache.info(metadata: game.metadata ?? [:], platform: variant.platform)
    let token = installChoice.ask(.init(surface: surface, gameID: id,
      heading: reason?.text ?? loc("Dove vuoi installarlo?"), primary: loc("Installa qui"),
      current: { [weak self] in
        guard let self, current(), let stored = self.state.games.first(where: { $0.id == game.id }) else { return false }
        return self.state.configured(stored).variants.contains { $0.id == variant.id && !$0.installed }
      }, answer: { [weak self] place in
        guard let self, let index = self.state.games.firstIndex(where: { $0.id == game.id }),
              let edition = self.state.configured(self.state.games[index]).variants.first(where: { $0.id == variant.id }) else { return }
        self.quickInstallGame(index: index, variant: edition, showDownloads: showDownloads, target: place.target, plan: request)
      }), size: request.answer.map { size($0.info, answered: true) } ?? size(remembered, answered: false))

    let registry = storageLibraries, disks = installVolumes
    storageWork.async { [weak self] in
      let mounts = InstallVolumes.mounts(), known = Result { try registry.list() }
      let statuses = (try? known.get()) ?? []
      let libraries = InstallPlace.libraries(statuses, standardRoot: registry.standardRoot, mounts: mounts)
      let standard = InstallPlace.standard(statuses, root: registry.standardRoot).map { [$0] } ?? []
      // Without any library Ready's own location comes first, otherwise it
      // is one more disk where a library can be made.
      let first = libraries + standard
      DispatchQueue.main.async {
        guard let self else { return }
        if case .failure(let error) = known {
          guard self.installChoice.answers(token) else { return }
          self.installChoice.close(returning: true)
          self.showError(error)
          return
        }
        self.installChoice.update(token, places: first)
        // Each disk is asked for its kind. One that has to wake up must not
        // hold back the libraries, nor the queue that reserves space.
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
          let others = InstallPlace.volumes(disks(), statuses: statuses)
          DispatchQueue.main.async { self?.installChoice.update(token, places: first + others, complete: true) }
        }
      }
    }
    request.whenAnswered { [weak self] answer in
      self?.installChoice.update(token, size: size(answer.info, answered: true))
    }
  }

  /// The store has the game for more than one system. This comes first, in
  /// the same place, and the libraries follow it.
  @MainActor func chooseEdition(of game: Game, editions: [GameVariant], select: @escaping (GameVariant) -> Void) {
    guard let (surface, id, current) = installSurface(game, opening: true) else { return }
    let places = editions.map { variant -> InstallPlace in
      let mac = variant.platform == .macOS
      let info = GameStorageDisplayCache.info(metadata: game.metadata ?? [:], platform: variant.platform)
      let bytes = GameInstallPlan.bytes(info, of: game.store) ?? info.reservationBytes
      return InstallPlace(target: .edition(variant.id), title: mac ? "macOS" : "Windows",
        subtitle: mac ? loc("Versione per Mac") : loc("Con il motore Windows di Ready"),
        symbol: mac ? "apple.logo" : "desktopcomputer",
        note: bytes.map { loc("Richiede %1$@", InstallPlace.bytes($0)) } ?? "")
    }
    installChoice.ask(.init(surface: surface, gameID: id, heading: loc("Quale versione vuoi installare?"),
      primary: loc("Continua"), continues: true, current: current, answer: { place in
        guard case .edition(let id) = place.target, let variant = editions.first(where: { $0.id == id }) else { return }
        select(variant)
      }), places: places, complete: true)
  }
}
