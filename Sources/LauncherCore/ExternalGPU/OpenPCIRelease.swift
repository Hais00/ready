// SPDX-License-Identifier: GPL-3.0-only
import Foundation

public struct OpenPCIReleaseVersion: Comparable, Sendable {
    private let major, minor, build: Int

    public init?(tag: String) {
        guard let match = tag.wholeMatch(of: #/v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.([1-9][0-9]*)/#),
              let major = Int(match.1), let minor = Int(match.2), let build = Int(match.3) else { return nil }
        self.major = major
        self.minor = minor
        self.build = build
    }

    /// The oldest driver the in-process engine works with: quiesced group release (AMD), NVIDIA's
    /// GID mailbox read and the development-team client admission it opens the driver with.
    public static let engineMinimum = OpenPCIReleaseVersion(tag: "v1.30.92")!

    public var tag: String { "v\(major).\(minor).\(build)" }
    public var marketingVersion: String { "\(major).\(minor)" }
    public var buildVersion: String { String(build) }

    public static func < (lhs: Self, rhs: Self) -> Bool {
        (lhs.major, lhs.minor, lhs.build) < (rhs.major, rhs.minor, rhs.build)
    }
}

public enum OpenPCIRegistration: Equatable, Sendable {
    case missing
    case pending
    case finishingUpgrade
    case installed(OpenPCIReleaseVersion?)

    public static func parse(_ output: String) -> Self {
        var installed = false
        var pending = false
        var versions: [OpenPCIReleaseVersion] = []
        for line in output.split(whereSeparator: \.isNewline) {
            guard let match = line.firstMatch(of: #/(?:^|\s)org\.openpci\.driver\s+\(([0-9.]+)\/([0-9]+)\)/#) else {
                continue
            }
            // sysextd can advertise the replacement as enabled while the
            // previous DriverKit process still owns the device. A further
            // activation can fail while these two registrations coexist.
            if line.contains("[terminating for upgrade via delegate]") {
                return .finishingUpgrade
            } else if line.contains("[activated enabled]") {
                installed = true
                if let version = OpenPCIReleaseVersion(tag: "v\(match.1).\(match.2)") {
                    versions.append(version)
                }
            } else {
                pending = true
            }
        }
        if installed { return .installed(versions.max()) }
        return pending ? .pending : .missing
    }
}

/// A completed SystemExtensions request can precede the registration change.
/// Only confirm the version that macOS actually reports as enabled.
public enum OpenPCIActivation: Equatable, Sendable {
    case active, approval, restart, unconfirmed

    public static func completed(_ requested: OpenPCIReleaseVersion, registration: OpenPCIRegistration?) -> Self {
        switch registration {
        case .installed(let version) where version == requested: return .active
        case .finishingUpgrade: return .restart
        default: return .unconfirmed
        }
    }

    public func notice(for version: OpenPCIReleaseVersion) -> (title: String, message: String) {
        let name = loc("OpenPCI %1$@ (build %2$@)", "\(version.marketingVersion)", "\(version.buildVersion)")
        switch self {
        case .active:
            return (loc("OpenPCI attivo"), loc("macOS ha confermato che %1$@ è attivo.", name))
        case .approval:
            return (loc("Approva OpenPCI"), loc("Per attivare %1$@, autorizza l’estensione in Impostazioni di Sistema.", name))
        case .restart:
            return (loc("Riavvio richiesto"), loc("macOS ha accettato %1$@. Salva il lavoro e riavvia il Mac per completare l’attivazione.", name))
        case .unconfirmed:
            return (loc("Attivazione da verificare"), loc("macOS ha accettato la richiesta per %1$@, ma la versione attiva non è ancora confermata. Riapri Ready per controllare lo stato.", name))
        }
    }
}

public enum OpenPCISIPStatus: Equatable, Sendable {
    case enabled, disabled, unknown

    public static func parse(_ output: String) -> Self {
        let status = output.trimmingCharacters(in: .whitespacesAndNewlines)
        switch status {
        case "System Integrity Protection status: enabled.": return .enabled
        case "System Integrity Protection status: disabled.": return .disabled
        default: return .unknown
        }
    }
}

public struct OpenPCIRelease: Equatable, Sendable {
    public let version: OpenPCIReleaseVersion
    public let url: URL
    public let sha256: String
    public let size: Int

    public static let listing = URL(string: "https://api.github.com/repos/Hais00/openpci/releases?per_page=30")!
    private static let downloadRoot = "https://github.com/Hais00/openpci/releases/download/"
    private static let maxArchiveBytes = 32 * 1024 * 1024

    private struct Entry: Decodable {
        struct Asset: Decodable {
            let name: String
            let browser_download_url: URL
            let digest: String?
            let size: Int
            let state: String
        }
        let tag_name: String
        let draft: Bool
        let assets: [Asset]
    }

    public static func newest(in data: Data) throws -> Self? {
        let releases = try JSONDecoder().decode([Entry].self, from: data)
        return releases.compactMap { entry -> Self? in
            guard !entry.draft, let version = OpenPCIReleaseVersion(tag: entry.tag_name) else { return nil }
            let name = "OpenPCI-\(version.tag).zip"
            let expected = downloadRoot + version.tag + "/" + name
            let matches = entry.assets.filter { $0.name == name }
            guard matches.count == 1, let asset = matches.first, asset.state == "uploaded",
                  asset.browser_download_url.absoluteString == expected,
                  (1...maxArchiveBytes).contains(asset.size),
                  let sha = asset.digest?.wholeMatch(of: #/sha256:([a-f0-9]{64})/#) else { return nil }
            return Self(version: version, url: asset.browser_download_url, sha256: String(sha.1), size: asset.size)
        }.max { $0.version < $1.version }
    }
}

/// Initial inventory and later attachments are deliberately separate events.
public struct ExternalGPUAttachmentHistory {
    private var known: Set<UInt64>

    public init(initial: Set<UInt64>) {
        known = initial
    }

    public mutating func update(_ ids: Set<UInt64>) -> Set<UInt64> {
        let new = ids.subtracting(known)
        known = ids
        return new
    }
}
