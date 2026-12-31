// SPDX-License-Identifier: GPL-3.0-only
import Foundation

public struct LibraryIntegrityReport: Equatable {
  public var totalGamesChecked = 0
  public var insertedGames: [String] = []
  public var newlyInstalledVariants: [String] = []
  public var unavailable: [String: String] = [:]
  public var hasChanges: Bool { !insertedGames.isEmpty || !newlyInstalledVariants.isEmpty }

  public var shortNotification: String {
    var parts = [String]()
    if !insertedGames.isEmpty { parts.append(loc("Nuovi giochi trovati · %1$@", "\(insertedGames.count)")) }
    if !newlyInstalledVariants.isEmpty { parts.append(loc("Installazioni ritrovate · %1$@", "\(newlyInstalledVariants.count)")) }
    if !unavailable.isEmpty { parts.append(loc("Installazioni non disponibili · %1$@", "\(unavailable.count)")) }
    return parts.isEmpty ? loc("Libreria verificata") : parts.joined(separator: " · ")
  }

  public var detailedMessage: String {
    var lines = [loc("Giochi controllati · %1$@", "\(totalGamesChecked)"), shortNotification]
    lines += (insertedGames + newlyInstalledVariants).prefix(8)
    if !unavailable.isEmpty {
      lines.append(loc("I riferimenti sono stati conservati. Ricollega il disco o verifica le cartelle dei giochi."))
    }
    return lines.joined(separator: "\n")
  }
}

public enum LibraryIntegrityReconciler {
  /// Disk availability is transient. Only the download manager owns queue
  /// records and locks. Neither missing files nor a failed scan uninstall games.
  public static func reconcile(state: LibraryState, paths: LauncherPaths,
                               storageLibraries: StorageLibraryRepository) -> (LibraryState, LibraryIntegrityReport) {
    var result = state
    var report = LibraryIntegrityReport()
    report.totalGamesChecked = state.games.count
    let libraries = (try? storageLibraries.installationLibraries()) ?? []
    let available = libraries.filter { [.online, .readOnly].contains($0.availability) }
    let registry = try? storageLibraries.load()

    // Recover an edition lost during a catalog refresh from the exact store
    // entry. Catalog membership, profile visibility and settings remain intact.
    for record in registry?.installations ?? [] where record.state == .installed {
      guard let library = available.first(where: { $0.id == record.libraryID })?.library,
            let i = result.games.firstIndex(where: { $0.store == record.store && $0.storeID == record.gameID })
      else { continue }
      let directory = library.rootPath + "/" + record.relativePath
      if record.launchVariant == nil, let known = result.games[i].variants.first(where: {
        $0.installed && $0.platform == record.platform && $0.installationRoot == directory
      }), (try? storageLibraries.validateLaunch(known)) != nil {
        try? storageLibraries.rememberLaunch(store: record.store, gameID: record.gameID, variant: known)
        continue
      }
      guard var variant = record.launchVariant, variant.installed, variant.platform == record.platform,
            variant.installationRoot == directory,
            let root = try? variant.installationDirectory(),
            StorageLibraryRepository.physicalPath(root.path) == directory,
            let exe = variant.executable, FileManager.default.fileExists(atPath: exe),
            !result.games[i].variants.contains(where: { $0.platform == variant.platform && $0.installed }) else { continue }
      if let working = variant.workingDirectory {
        guard let path = StorageLibraryRepository.physicalPath(working),
              path == directory || path.hasPrefix(directory + "/") else { continue }
      }
      if let j = result.games[i].variants.firstIndex(where: { $0.platform == variant.platform }) {
        variant.id = result.games[i].variants[j].id
        result.games[i].variants[j] = variant
      } else {
        result.games[i].variants.append(variant)
      }
      report.newlyInstalledVariants.append(result.games[i].title)
    }

    let roots = available.map { URL(fileURLWithPath: $0.library.rootPath, isDirectory: true) }
    let home = storageLibraries.standardRoot.deletingLastPathComponent()
    let discoveries = (try? LocalDiscovery.steamLibraries(extraRoots: roots, home: home)) ?? []
    for var game in discoveries where !game.variants.isEmpty {
      if let i = result.games.firstIndex(where: { $0.id == game.id }) {
        // Discovery may list installers and alternate EXEs. Never overwrite
        // a known store launcher or its arguments with a filesystem guess.
        let installed = result.games[i].variants.filter(\.installed)
        for variant in game.variants where variant.installed {
          if installed.contains(where: { $0.platform == variant.platform }) { continue }
          if let j = result.games[i].variants.firstIndex(where: { $0.id == variant.id }) {
            result.games[i].variants[j] = variant
          } else {
            result.games[i].variants.append(variant)
          }
          report.newlyInstalledVariants.append(game.title)
        }
      } else {
        game.profileIDs = [state.activeProfile]
        result.games.append(game)
        report.insertedGames.append(game.title)
      }
    }

    for game in result.games {
      for variant in result.configured(game).variants where variant.installed {
        guard let exe = variant.executable else { continue }
        if let status = libraries.first(where: { exe.hasPrefix($0.library.rootPath + "/") }),
           ![.online, .readOnly].contains(status.availability) {
          report.unavailable[exe] = status.availability == .changedVolume
            ? loc("Il disco o la cartella non corrisponde alla libreria registrata.")
            : loc("Ricollega il disco della libreria %1$@ per giocare.", status.library.name)
        } else if !FileManager.default.fileExists(atPath: exe) {
          report.unavailable[exe] = loc("Programma di avvio non disponibile. Verifica la cartella del gioco.")
        }
      }
    }
    return (result, report)
  }
}
