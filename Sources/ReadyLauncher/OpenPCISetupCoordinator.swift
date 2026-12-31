// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import IOKit
import LauncherCore

struct OpenPCISetupStatus {
    var devices: [ExternalGPUDeviceInfo] = []
    var detail = ""
}

/// Installation is optional and user-initiated. A status refresh never
/// prompts, downloads a release or changes the system extension.
@MainActor
final class OpenPCISetupCoordinator {
    private let observer = ExternalGPUHardwareObserver()
    private var observing = false
    private let readRegistration: @Sendable () throws -> OpenPCIRegistration
    private var actionNotice: String?

    init(readRegistration: @escaping @Sendable () throws -> OpenPCIRegistration = {
        try OpenPCIInstaller.registration()
    }) {
        self.readRegistration = readRegistration
    }
    private var task: Task<Void, Never>?
    private(set) var registration: OpenPCIRegistration?
    private(set) var status = OpenPCISetupStatus()
    private(set) var busy = false
    var onStatusChanged: (() -> Void)?
    var publishSettings: (() -> Void)?
    var changesAllowed: () -> Bool = { true }

    var installed: Bool {
        if case .installed = registration { return true }
        return false
    }

    var canInstall: Bool {
        guard !busy, changesAllowed() else { return false }
        switch registration {
        case .missing: return true
        case .installed(let version): return version.map { $0 < .engineMinimum } ?? true
        default: return false
        }
    }

    var canUninstall: Bool { installed && !busy && changesAllowed() }

    func start() {
        guard !observing else { return }
        observing = true
        status.devices = observer.start { [weak self] devices in
            self?.status.devices = devices
            self?.refreshStatus()
        }
        refreshStatus()
    }

    func stop() {
        if observing { observer.stop() }
        observing = false
        task?.cancel()
        task = nil
        publishSettings = nil
        onStatusChanged = nil
    }

    func refreshStatus() {
        guard !busy else { return }
        task?.cancel()
        let read = readRegistration
        task = Task { [weak self] in
            let current = await Task.detached(priority: .utility) { try? read() }.value
            guard let self, !Task.isCancelled else { return }
            if current != self.registration { self.actionNotice = nil }
            self.registration = current
            self.status.detail = self.actionNotice ?? Self.describe(current)
            self.publish()
            if !Task.isCancelled { self.task = nil }
        }
    }

    static func describe(_ state: OpenPCIRegistration?) -> String {
        switch state {
        case .none: return loc("Impossibile verificare lo stato di OpenPCI")
        case .missing: return loc("OpenPCI non installato")
        case .pending: return loc("OpenPCI in attesa di approvazione o riavvio")
        case .finishingUpgrade: return loc("Riavvia il Mac per completare l’aggiornamento di OpenPCI")
        case .installed(let version):
            guard let version else { return loc("OpenPCI installato") }
            let name = loc("OpenPCI %1$@ (build %2$@)", version.marketingVersion, version.buildVersion)
            return version < .engineMinimum
                ? loc("Aggiornamento OpenPCI richiesto · %1$@", name)
                : loc("OpenPCI attivo") + " · " + version.tag
        }
    }

    func install() { change(removing: false) }
    func uninstall() { change(removing: true) }

    private func change(removing: Bool) {
        guard removing ? canUninstall : canInstall else { return }
        task?.cancel()
        busy = true
        actionNotice = nil
        status.detail = removing ? loc("Rimozione di OpenPCI…") : loc("Scaricamento di OpenPCI…")
        publish()
        task = Task { [weak self] in
            guard let self else { return }
            let message: String?
            do {
                if removing {
                    guard self.changesAllowed() else { throw Self.inUse }
                    let result = try await OpenPCIInstaller.uninstall()
                    switch result {
                    case .removed: message = nil
                    case .approval: message = loc("Completa l’approvazione di OpenPCI in Impostazioni di Sistema")
                    case .restart: message = loc("Riavvia il Mac per completare la rimozione di OpenPCI.")
                    case .unconfirmed: message = loc("Rimozione di OpenPCI non confermata da macOS.")
                    }
                } else {
                    switch await Task.detached(priority: .utility, operation: { OpenPCIInstaller.sipStatus() }).value {
                    case .enabled: throw LauncherError.unavailable(loc("SIP abilitata · Installazione OpenPCI bloccata"))
                    case .unknown: throw LauncherError.unavailable(loc("Stato di SIP non verificabile"))
                    case .disabled: break
                    }
                    guard let release = try await OpenPCIInstaller.latestRelease(), release.version >= .engineMinimum else {
                        throw LauncherError.unavailable(loc("GitHub non contiene una release OpenPCI con checksum verificabile."))
                    }
                    try Task.checkCancellation()
                    guard self.changesAllowed() else { throw Self.inUse }
                    let result = try await OpenPCIInstaller.install(release, allowed: { [weak self] in
                        self?.changesAllowed() == true
                    })
                    switch result {
                    case .active: message = nil
                    case .approval: message = loc("Completa l’approvazione di OpenPCI in Impostazioni di Sistema")
                    case .restart: message = loc("Riavvia il Mac per attivare OpenPCI")
                    case .unconfirmed: message = loc("Attivazione OpenPCI da verificare")
                    }
                }
            } catch {
                message = locError(error)
            }
            let state = await Task.detached(priority: .utility) { try? OpenPCIInstaller.registration() }.value
            guard !Task.isCancelled else { return }
            self.registration = state
            self.actionNotice = message
            self.status.detail = message ?? Self.describe(state)
            self.busy = false
            self.task = nil
            self.publish()
        }
    }

    static var inUse: LauncherError {
        .unavailable(loc("Apri Ready sul Mac senza sessioni GPU attive prima di modificare OpenPCI."))
    }

    private func publish() {
        publishSettings?()
        onStatusChanged?()
    }
}

extension AppDelegate {
    @MainActor var openPCIManager: OpenPCISetupCoordinator {
        if let setup = openPCISetup { return setup }
        let setup = OpenPCISetupCoordinator()
        setup.changesAllowed = { [weak self] in
            guard let self else { return false }
            return self.session?.running != true && self.pendingLaunch == nil &&
                !self.gameCloseActive && !self.maintenanceInProgress && self.displayLibraryProbe?.directLibrary != true &&
                self.displayLibraryProbe?.rendersLibraryOnMonitor != true
        }
        setup.publishSettings = { [weak self] in self?.refreshOpenPCISetupDisplay() }
        openPCISetup = setup
        return setup
    }

    @MainActor func startOpenPCISetup() {
        guard !CommandLine.arguments.contains("--launch-installed-game"), window != nil else { return }
        openPCIManager.start()
    }

    @MainActor func refreshOpenPCISetupDisplay() {
        displayOutputSettingsView?.updateOpenPCI()
        if canvas?.section == .settings { pages.refreshSystemInfo() }
        if let window, let setup = openPCISetup?.status {
            window.subtitle = setup.devices.isEmpty ? "" :
                loc("GPU esterna rilevata") + (setup.detail.isEmpty ? "" : " · " + setup.detail)
        }
    }
}

/// Display name and board identity of an external GPU, read from its IORegistry entry.
struct ExternalGPUDescription {
    let pciID: String
    let name: String
    let subsystemID: String?
    /// Board maker and model from the PCI ID database, when it knows the card's subsystem.
    let board: String?

    init(_ device: ExternalGPUDeviceInfo) {
        pciID = device.pciID
        let fallback = "GPU PCI " + device.pciID
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(device.pciRegistryID))
        let database = { (subVendor: UInt16?, subDevice: UInt16?) in
            PCIDeviceNames.shared.name(vendor: device.vendorID, device: device.deviceID,
                                       subsystemVendor: subVendor.map(UInt32.init), subsystem: subDevice.map(UInt32.init))
        }
        guard service != 0 else {
            let known = database(nil, nil)
            name = known?.product ?? fallback
            board = nil
            subsystemID = nil
            return
        }
        defer { IOObjectRelease(service) }
        func property(_ key: String) -> Any? {
            IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue()
        }
        func pciWord(_ key: String) -> UInt16? {
            guard let data = property(key) as? Data, data.count >= 2 else { return nil }
            return data.withUnsafeBytes { UInt16(littleEndian: $0.loadUnaligned(as: UInt16.self)) }
        }
        let subVendor = pciWord("subsystem-vendor-id"), subDevice = pciWord("subsystem-id")
        if let subVendor, let subDevice {
            subsystemID = String(format: "%04x:%04x", subVendor, subDevice)
        } else {
            subsystemID = nil
        }
        let model = property("model")
        let modelName = (model as? String) ?? (model as? Data).flatMap {
            String(data: $0.prefix { $0 != 0 }, encoding: .utf8)
        }
        // macOS names a GPU only when one of its own drivers matched it; else the PCI ID database.
        let known = database(subVendor, subDevice)
        name = modelName.flatMap { $0.isEmpty ? nil : $0 } ?? known?.product ?? fallback
        board = known?.board
    }
}
