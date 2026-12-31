// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import AppKit
import CoreServices
import LauncherCore

protocol LibraryIntegrityWatcherDelegate: AnyObject {
  func libraryWatcherDidDetectChanges()
}

final class LibraryIntegrityWatcher {
  private var stream: FSEventStreamRef?
  private let queue = DispatchQueue(label: "ready.library.integrity.watcher", qos: .utility)
  private weak var delegate: LibraryIntegrityWatcherDelegate?
  private var debounceWorkItem: DispatchWorkItem?
  private let debounceInterval: TimeInterval = 1.5
  private(set) var watchedPaths: [String] = []

  init(delegate: LibraryIntegrityWatcherDelegate) {
    self.delegate = delegate
  }

  deinit {
    stop()
  }

  func start(paths: [String]) {
    stop()
    guard !paths.isEmpty else { return }
    self.watchedPaths = paths

    var context = FSEventStreamContext(
      version: 0,
      info: Unmanaged.passUnretained(self).toOpaque(),
      retain: nil,
      release: nil,
      copyDescription: nil
    )

    let callback: FSEventStreamCallback = { (streamRef, clientCallBackInfo, numEvents, eventPaths, eventFlags, eventIds) in
      guard let info = clientCallBackInfo else { return }
      let watcher = Unmanaged<LibraryIntegrityWatcher>.fromOpaque(info).takeUnretainedValue()
      watcher.handleFSEvent()
    }

    guard let s = FSEventStreamCreate(
      kCFAllocatorDefault,
      callback,
      &context,
      paths as CFArray,
      FSEventStreamEventId(kFSEventStreamEventIdSinceNow),
      1.0,
      FSEventStreamCreateFlags(kFSEventStreamCreateFlagUseCFTypes | kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer)
    ) else { return }

    self.stream = s
    FSEventStreamSetDispatchQueue(s, queue)
    FSEventStreamStart(s)
  }

  func stop() {
    debounceWorkItem?.cancel()
    debounceWorkItem = nil
    if let s = stream {
      FSEventStreamStop(s)
      FSEventStreamInvalidate(s)
      FSEventStreamRelease(s)
      stream = nil
    }
    watchedPaths = []
  }

  private func handleFSEvent() {
    DispatchQueue.main.async { [weak self] in
      guard let self else { return }
      self.debounceWorkItem?.cancel()
      let item = DispatchWorkItem { [weak self] in
        self?.delegate?.libraryWatcherDidDetectChanges()
      }
      self.debounceWorkItem = item
      DispatchQueue.main.asyncAfter(deadline: .now() + self.debounceInterval, execute: item)
    }
  }
}

extension AppDelegate: LibraryIntegrityWatcherDelegate {
  func libraryWatcherDidDetectChanges() {
    DispatchQueue.main.async { [weak self] in
      guard let self else { return }
      MainActor.assumeIsolated {
        self.performIntegrityReconciliation(manual: false)
      }
    }
  }

  @MainActor func startLibraryWatcher() {
    updateLibraryWatcherPaths()
    performIntegrityReconciliation(manual: false)

    if volumeObservers.isEmpty {
      for event in [NSWorkspace.didMountNotification, NSWorkspace.didUnmountNotification, NSWorkspace.didRenameVolumeNotification] {
        let observer = NSWorkspace.shared.notificationCenter.addObserver(forName: event, object: nil, queue: .main) { [weak self] _ in
          MainActor.assumeIsolated {
            self?.updateLibraryWatcherPaths()
            self?.performIntegrityReconciliation(manual: false)
            self?.readyDownloads?.repairPendingLaunches()
          }
        }
        volumeObservers.append(observer)
      }
    }
    if appActiveObserver == nil {
      appActiveObserver = NotificationCenter.default.addObserver(
        forName: NSApplication.didBecomeActiveNotification,
        object: nil,
        queue: .main
      ) { [weak self] _ in
        MainActor.assumeIsolated {
          self?.performIntegrityReconciliation(manual: false)
        }
      }
    }
  }

  @MainActor func updateLibraryWatcherPaths() {
    var pathsToWatch = Set<String>()

    if let registry = try? storageLibraries.load() {
      for lib in registry.libraries where !lib.isRemoved {
        let p = lib.rootPath
        if FileManager.default.fileExists(atPath: p) {
          pathsToWatch.insert(p)
        }
      }
    }

    let defaultSteam = (NSHomeDirectory() as NSString).appendingPathComponent("Library/Application Support/Steam/steamapps")
    if FileManager.default.fileExists(atPath: defaultSteam) {
      pathsToWatch.insert(defaultSteam)
    }

    let steamRoot = (NSHomeDirectory() as NSString).appendingPathComponent("Library/Application Support/Steam")
    let vdfPath = (steamRoot as NSString).appendingPathComponent("steamapps/libraryfolders.vdf")
    if let s = try? String(contentsOfFile: vdfPath),
       let obj = try? KeyValues.parse(s)["libraryfolders"]?.object {
      for (_, entry) in obj {
        if let p = entry["path"]?.string {
          let apps = (p as NSString).appendingPathComponent("steamapps")
          if FileManager.default.fileExists(atPath: apps) {
            pathsToWatch.insert(apps)
          } else if FileManager.default.fileExists(atPath: p) {
            pathsToWatch.insert(p)
          }
        }
      }
    }

    for game in state.games {
      if game.store == .local && !game.storeID.isEmpty {
        let parent = (game.storeID as NSString).deletingLastPathComponent
        if FileManager.default.fileExists(atPath: parent) {
          pathsToWatch.insert(parent)
        }
      }
      for variant in game.variants where variant.installed {
        if let root = variant.installationRoot {
          if FileManager.default.fileExists(atPath: root) {
            pathsToWatch.insert(root)
          }
          let parent = (root as NSString).deletingLastPathComponent
          if FileManager.default.fileExists(atPath: parent) {
            pathsToWatch.insert(parent)
          }
          let grandParent = (parent as NSString).deletingLastPathComponent
          if FileManager.default.fileExists(atPath: grandParent) {
            pathsToWatch.insert(grandParent)
          }
        }
      }
    }

    let resolvedPaths = Array(pathsToWatch).sorted()
    if libraryWatcher == nil {
      libraryWatcher = LibraryIntegrityWatcher(delegate: self)
    }
    if libraryWatcher?.watchedPaths != resolvedPaths { libraryWatcher?.start(paths: resolvedPaths) }
  }

  @objc func manualLibraryIntegrityCheck() {
    MainActor.assumeIsolated {
      guard !maintenanceInProgress, session?.running != true else {
        showError(LauncherError.unavailable(loc("Attendi il termine del gioco prima di verificare la libreria.")))
        return
      }
      performIntegrityReconciliation(manual: true)
    }
  }

  @MainActor func performIntegrityReconciliation(manual: Bool, completion: ((LibraryIntegrityReport) -> Void)? = nil) {
    guard !integrityReconciliationInProgress else {
      if manual { showError(LauncherError.unavailable(loc("Controllo libreria già in corso."))) }
      else { pendingIntegrityCheck = true }
      return
    }
    guard session?.running != true, !maintenanceInProgress else {
      if manual { showError(LauncherError.unavailable(loc("Attendi il termine del gioco prima del controllo."))) }
      return
    }

    integrityReconciliationInProgress = true
    if manual {
      canvas.showStatus(loc("Verifica integrità ed esistenza giochi in corso…"))
      canvas.refresh()
    }

    let snapshot = self.state
    let paths = self.paths
    let storageRepo = self.storageLibraries

    DispatchQueue.global(qos: .utility).async { [weak self, paths, storageRepo] in
      let (updatedState, report) = LibraryIntegrityReconciler.reconcile(state: snapshot, paths: paths, storageLibraries: storageRepo)
      DispatchQueue.main.async { [weak self] in
        guard let self else { return }
        MainActor.assumeIsolated {
          self.integrityReconciliationInProgress = false
          defer {
            if self.pendingIntegrityCheck {
              self.pendingIntegrityCheck = false
              self.performIntegrityReconciliation(manual: false)
            }
          }
          // Never save a stale snapshot over a store refresh, a new
          // download, a profile switch or a settings change.
          guard self.state.activeProfile == snapshot.activeProfile else { return }
          let availabilityChanged = self.unavailableLaunches != report.unavailable
          self.unavailableLaunches = report.unavailable
          self.updateLibraryWatcherPaths()
          if report.hasChanges {
            let original = Dictionary(snapshot.games.map { ($0.id, $0.variants) }, uniquingKeysWith: { first, _ in first })
            let positions = Dictionary(self.state.games.enumerated().map { ($0.element.id, $0.offset) }, uniquingKeysWith: { first, _ in first })
            for game in updatedState.games {
              if let current = positions[game.id] {
                guard let old = original[game.id],
                      old != game.variants, self.state.games[current].variants == old else { continue }
                self.state.games[current].variants = game.variants
              } else if original[game.id] == nil {
                self.state.games.append(game)
              }
            }
            do { try self.persist() } catch { self.showError(error) }
            if let currentDetail = self.gameDetailID {
              if !self.state.games.contains(where: { $0.id == currentDetail }) {
                self.gameDetailView = nil
                self.gameDetailID = nil
                self.pages.cancelCurrent()
              } else {
                self.refreshGameDetails()
              }
            }
          }
          if availabilityChanged {
            self.refreshGameDetails()
            self.displayLibraryProbe?.updateLibrary()
          }
          if manual {
            self.canvas.showStatus("")
            self.presentDialog(
              title: loc("Controllo integrità ed esistenza"),
              message: report.detailedMessage,
              actions: [.init(loc("Chiudi"), role: .primary)]
            ) { _ in }
          } else if report.hasChanges {
            self.canvas.showStatus(report.shortNotification)
            DispatchQueue.main.asyncAfter(deadline: .now() + 6) { [weak self] in
              guard let self else { return }
              MainActor.assumeIsolated {
                if self.canvas.message == report.shortNotification {
                  self.canvas.showStatus("")
                  self.canvas.refresh()
                }
              }
            }
          }
          completion?(report)
        }
      }
    }
  }
}
