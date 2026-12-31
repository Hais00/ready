// SPDX-License-Identifier: GPL-3.0-only
import CryptoKit
import Foundation
import LauncherCore

enum OpenPCIInstaller {
    typealias Activation = OpenPCIActivation

    private static let driverID = "org.openpci.driver"
    private static let installerID = "org.openpci.app"
    private static let installDirectory = URL(fileURLWithPath: "/Applications", isDirectory: true)
    static let upgradeMessage = loc("macOS sta ancora chiudendo la versione precedente di OpenPCI. Riavvia il Mac, poi riapri Ready e riprova l’aggiornamento.")

    static func registration() throws -> OpenPCIRegistration {
        let listing = try run("/usr/bin/systemextensionsctl", ["list"])
        return OpenPCIRegistration.parse(listing)
    }

    static func sipStatus() -> OpenPCISIPStatus {
        guard let output = try? run("/usr/bin/csrutil", ["status"]) else { return .unknown }
        return OpenPCISIPStatus.parse(output)
    }

    static func latestRelease() async throws -> OpenPCIRelease? {
        var request = URLRequest(url: OpenPCIRelease.listing, timeoutInterval: 20)
        request.setValue("application/vnd.github+json", forHTTPHeaderField: "Accept")
        let (data, response) = try await URLSession.shared.data(for: request)
        try requireSuccess(response)
        return try OpenPCIRelease.newest(in: data)
    }

    static func install(_ release: OpenPCIRelease, allowed: @escaping @MainActor () -> Bool) async throws -> Activation {
        let (download, response) = try await URLSession.shared.download(from: release.url)
        defer { try? FileManager.default.removeItem(at: download) }
        try requireSuccess(response)
        let host = response.url?.host?.lowercased()
        guard response.url?.scheme == "https",
              host == "github.com" || host == "release-assets.githubusercontent.com" ||
                host == "objects.githubusercontent.com" else {
            throw failure(loc("Il download di OpenPCI proviene da un indirizzo inatteso."))
        }
        let bytes = try download.resourceValues(forKeys: [.fileSizeKey]).fileSize
        guard bytes == release.size else { throw failure(loc("Il download di OpenPCI è incompleto.")) }
        let archive = try Data(contentsOf: download, options: .mappedIfSafe)
        let digest = SHA256.hash(data: archive).map { String(format: "%02x", $0) }.joined()
        guard digest == release.sha256 else { throw failure(loc("Il checksum di OpenPCI non coincide con la release.")) }
        try Task.checkCancellation()
        guard await allowed() else { throw await OpenPCISetupCoordinator.inUse }
        return try await Task.detached(priority: .userInitiated) {
            guard sipStatus() == .disabled else {
                throw failure(loc("SIP attiva o non verificabile. L’installazione della build di sviluppo è bloccata."))
            }
            return try installArchive(download, version: release.version)
        }.value
    }

    private static func installArchive(_ archive: URL, version: OpenPCIReleaseVersion) throws -> Activation {
        // The driver state can change while the confirmation sheet is open
        // or the archive is being downloaded. Leave the existing app intact.
        switch try registration() {
        case .finishingUpgrade: throw failure(upgradeMessage)
        case .pending: throw failure(loc("OpenPCI in attesa di approvazione o riavvio"))
        case .installed(let installed?) where installed >= version: return .active
        default: break
        }
        let files = FileManager.default
        let staging = files.temporaryDirectory.appendingPathComponent("ready-openpci-\(UUID().uuidString)")
        try files.createDirectory(at: staging, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
        defer { try? files.removeItem(at: staging) }
        let entries = try run("/usr/bin/tar", ["-tf", archive.path]).split(whereSeparator: \.isNewline)
        guard !entries.isEmpty, entries.count <= 256, entries.allSatisfy({ entry in
            let components = entry.split(separator: "/")
            return !entry.hasPrefix("/") && components.first == "OpenPCI.app" &&
                !components.contains(".") && !components.contains("..")
        }) else { throw failure(loc("L’archivio OpenPCI contiene percorsi inattesi.")) }
        // macOS bsdtar's default extraction also rejects traversal through symlinks.
        _ = try run("/usr/bin/tar", ["-x", "-k", "-f", archive.path, "-C", staging.path])
        let source = staging.appendingPathComponent("OpenPCI.app", isDirectory: true)
        let destination = installDirectory.appendingPathComponent("OpenPCI.app", isDirectory: true)
        try verifyPackage(source, version: version)
        guard files.isWritableFile(atPath: installDirectory.path) else {
            throw failure(loc("Ready non ha i permessi per scrivere in Applicazioni."))
        }

        // Stage the replacement on the same volume so the final rename is local.
        let working = installDirectory.appendingPathComponent(".ready-openpci-\(UUID().uuidString)")
        try files.createDirectory(at: working, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
        let candidate = working.appendingPathComponent("OpenPCI.app", isDirectory: true)
        let previous = working.appendingPathComponent("Previous.app", isDirectory: true)
        defer {
            try? files.removeItem(at: candidate)
            if !files.fileExists(atPath: previous.path) { try? files.removeItem(at: working) }
        }
        try files.copyItem(at: source, to: candidate)
        try verifyPackage(candidate, version: version)
        let hadPrevious = files.fileExists(atPath: destination.path)
        if hadPrevious {
            guard destination.resolvingSymlinksInPath() == destination.standardizedFileURL,
                  Bundle(url: destination)?.bundleIdentifier == installerID else {
                throw failure(loc("In Applicazioni esiste già un’app OpenPCI con identità diversa."))
            }
            try files.moveItem(at: destination, to: previous)
        }

        var moved = false
        do {
            try files.moveItem(at: candidate, to: destination)
            moved = true
            let activation = try activate(destination, version: version)
            if hadPrevious { try? files.removeItem(at: previous) }
            return activation
        } catch {
            if moved { try files.moveItem(at: destination, to: candidate) }
            if hadPrevious { try files.moveItem(at: previous, to: destination) }
            throw error
        }
    }

    private static func verifyPackage(_ app: URL, version: OpenPCIReleaseVersion) throws {
        let dext = app.appendingPathComponent("Contents/Library/SystemExtensions/\(driverID).dext",
                                              isDirectory: true)
        for (bundle, identifier) in [(app, installerID), (dext, driverID)] {
            guard bundle.resolvingSymlinksInPath() == bundle.standardizedFileURL,
                  let metadata = metadata(for: bundle),
                  metadata["CFBundleIdentifier"] as? String == identifier,
                  metadata["CFBundleShortVersionString"] as? String == version.marketingVersion,
                  metadata["CFBundleVersion"] as? String == version.buildVersion else {
                throw failure(loc("Il pacchetto OpenPCI non corrisponde alla versione richiesta."))
            }
            _ = try run("/usr/bin/codesign", ["--verify", "--strict", bundle.path])
        }
    }

    private static func metadata(for bundle: URL) -> [String: Any]? {
        for relative in ["Contents/Info.plist", "Info.plist"] {
            if let data = try? Data(contentsOf: bundle.appendingPathComponent(relative)),
               let plist = try? PropertyListSerialization.propertyList(from: data, format: nil),
               let metadata = plist as? [String: Any] { return metadata }
        }
        return nil
    }

    enum Removal: Equatable { case removed, approval, restart, unconfirmed }

    /// The installed host owns the SystemExtensions entitlement. Never
    /// delete it or the DEXT directory to emulate a completed deactivation.
    static func uninstall() async throws -> Removal {
        try await Task.detached(priority: .userInitiated) {
            switch try registration() {
            case .missing: return Removal.removed
            case .installed: break
            default: throw failure(loc("OpenPCI in attesa di approvazione o riavvio"))
            }
            let app = installDirectory.appendingPathComponent("OpenPCI.app", isDirectory: true)
            guard let info = metadata(for: app),
                  let marketing = info["CFBundleShortVersionString"] as? String,
                  let build = info["CFBundleVersion"] as? String,
                  let version = OpenPCIReleaseVersion(tag: "v" + marketing + "." + build) else {
                throw failure(loc("Il pacchetto OpenPCI non corrisponde alla versione richiesta."))
            }
            try verifyPackage(app, version: version)
            let (status, output) = try driverCommand(app, argument: "--deactivate-driver")
            return removal(status: status, output: output, registration: try? registration())
        }.value
    }

    static func removal(status: Int32, output: String, registration: OpenPCIRegistration?) -> Removal {
        let states = events(output, operation: "deactivate")
        if status == 0 && states.last == "completed" && registration == .missing { return .removed }
        if status == 4 && states.last == "requires-restart" { return .restart }
        if status == 5 && states.contains("needs-user-approval") { return .approval }
        return .unconfirmed
    }

    private static func driverCommand(_ app: URL, argument: String) throws -> (Int32, String) {
        let executable = app.appendingPathComponent("Contents/MacOS/OpenPCI")
        guard executable.resolvingSymlinksInPath() == executable.standardizedFileURL,
              FileManager.default.isExecutableFile(atPath: executable.path) else {
            throw failure(loc("L’eseguibile di attivazione OpenPCI non è valido."))
        }
        return try process(executable.path, [argument])
    }

    private static func events(_ output: String, operation: String) -> [String] {
        output.split(whereSeparator: \.isNewline).compactMap { line -> String? in
            guard let object = try? JSONSerialization.jsonObject(with: Data(line.utf8)) as? [String: Any],
                  object["bundleID"] as? String == driverID,
                  object["operation"] as? String == operation else { return nil }
            return object["state"] as? String
        }
    }

    private static func activate(_ app: URL, version: OpenPCIReleaseVersion) throws -> Activation {
        let (status, output) = try driverCommand(app, argument: "--activate-driver")
        let states = events(output, operation: "activate")
        if status == 0 && states.last == "completed" {
            return .completed(version, registration: try? registration())
        }
        if status == 4 && states.last == "requires-restart" { return .restart }
        if status == 5 && states.contains("needs-user-approval") { return .approval }
        if (try? registration()) == .finishingUpgrade { throw failure(upgradeMessage) }
        throw failure(loc("macOS ha rifiutato la richiesta di attivazione OpenPCI."))
    }

    private static func requireSuccess(_ response: URLResponse) throws {
        guard let response = response as? HTTPURLResponse, (200..<300).contains(response.statusCode) else {
            throw failure(loc("GitHub non ha restituito una release OpenPCI utilizzabile."))
        }
    }

    private static func run(_ path: String, _ arguments: [String]) throws -> String {
        let (status, output) = try process(path, arguments)
        guard status == 0 else {
            throw failure(output.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
                          ? loc("Il controllo OpenPCI non è riuscito.") : String(output.prefix(1000)))
        }
        return output
    }

    private static func process(_ path: String, _ arguments: [String]) throws -> (Int32, String) {
        let process = Process()
        let pipe = Pipe()
        process.executableURL = URL(fileURLWithPath: path)
        process.arguments = arguments
        process.standardOutput = pipe
        process.standardError = pipe
        process.environment = ProcessInfo.processInfo.environment.merging(["LC_ALL": "C", "LANG": "C"]) { _, new in new }
        try process.run()
        try? pipe.fileHandleForWriting.close()
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        return (process.terminationStatus, String(decoding: data, as: UTF8.self))
    }

    private static func failure(_ message: String) -> LauncherError { .unavailable(message) }
}
