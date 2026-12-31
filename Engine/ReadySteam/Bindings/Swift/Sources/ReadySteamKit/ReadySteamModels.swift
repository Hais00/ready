// SPDX-License-Identifier: GPL-3.0-only

import Foundation
import ReadySteam

// MARK: - Internal C ABI Marshaling Helpers

internal func makeStructHeader<T>(_ type: T.Type) -> rs_struct_header_t {
    let abi = (UInt32(RS_ABI_VERSION_MAJOR & 0xFF) << 24)
        | (UInt32(RS_ABI_VERSION_MINOR & 0xFF) << 16)
        | (UInt32(RS_ABI_VERSION_PATCH & 0xFFFF))
    return rs_struct_header_t(
        struct_size: UInt32(MemoryLayout<T>.stride),
        abi_version: abi
    )
}

internal func decodeFixedCString<T>(_ tuple: T) -> String {
    withUnsafeBytes(of: tuple) { raw in
        let bytes = raw.bindMemory(to: UInt8.self)
        if let nul = bytes.firstIndex(of: 0) {
            return String(decoding: bytes[..<nul], as: UTF8.self)
        }
        return String(decoding: bytes, as: UTF8.self)
    }
}

internal func copyCString(_ ptr: UnsafePointer<CChar>?) -> String? {
    guard let ptr else { return nil }
    return String(cString: ptr)
}

internal func copyCStringArray(
    _ ptr: UnsafeMutablePointer<UnsafePointer<CChar>>?,
    count: UInt32
) -> [String] {
    guard let ptr, count > 0 else { return [] }
    let buffer = UnsafeBufferPointer(start: ptr, count: Int(count))
    return buffer.map { String(cString: $0) }
}

internal func copyUUIDTuple(_ uuid: UUID) -> (
    UInt8, UInt8, UInt8, UInt8, UInt8, UInt8, UInt8, UInt8,
    UInt8, UInt8, UInt8, UInt8, UInt8, UInt8, UInt8, UInt8
) {
    uuid.uuid
}

internal func withOptionalCString<Result>(
    _ string: String?,
    _ body: (UnsafePointer<CChar>?) throws -> Result
) rethrows -> Result {
    if let string {
        return try string.withCString { try body($0) }
    } else {
        return try body(nil)
    }
}

// MARK: - Enumerations

public enum TransportMode: UInt32, Sendable, Equatable, Hashable {
    case direct = 0
    case ipc = 1

    public init(rawCValue: rs_transport_mode_t) {
        self = TransportMode(rawValue: rawCValue) ?? .direct
    }
}

public enum LogLevel: UInt32, Sendable, Equatable, Hashable {
    case none = 0
    case error = 1
    case warn = 2
    case info = 3
    case debug = 4

    public init(rawCValue: rs_log_level_t) {
        self = LogLevel(rawValue: rawCValue) ?? .warn
    }
}

public enum ConnectionState: UInt32, Sendable, Equatable, Hashable {
    case offline = 0
    case connecting = 1
    case authenticating = 2
    case online = 3
    case reconnecting = 4
    case authorizationRequired = 5
    case loggedOut = 6

    public init(rawCValue: rs_connection_state_t) {
        self = ConnectionState(rawValue: rawCValue) ?? .offline
    }
}

public enum ConnectionResultContext: UInt32, Sendable, Equatable, Hashable {
    case none = 0
    case loggedOff = 1
    case logonResponse = 2
    case transportCleanup = 3
    case transportConnect = 4
    case logonStart = 5

    public init(rawCValue: rs_conn_result_context_t) {
        self = ConnectionResultContext(rawValue: rawCValue) ?? .none
    }
}

public enum AuthMethod: UInt32, Sendable, Equatable, Hashable {
    case qr = 0
    case password = 1

    public init(rawCValue: rs_auth_method_t) {
        self = AuthMethod(rawValue: rawCValue) ?? .qr
    }
}

public enum GuardMethod: UInt32, Sendable, Equatable, Hashable {
    case deviceCode = 0
    case emailCode = 1
    case deviceConfirmation = 2

    public init(rawCValue: rs_guard_method_t) {
        self = GuardMethod(rawValue: rawCValue) ?? .deviceCode
    }
}

public enum PersonaState: UInt32, Sendable, Equatable, Hashable {
    case offline = 0
    case online = 1
    case busy = 2
    case away = 3
    case snooze = 4
    case lookingToTrade = 5
    case lookingToPlay = 6
    case invisible = 7

    public init(rawCValue: rs_persona_state_t) {
        self = PersonaState(rawValue: rawCValue) ?? .offline
    }
}

public enum FriendRelationship: UInt32, Sendable, Equatable, Hashable {
    case none = 0
    case blocked = 1
    case requestRecipient = 2
    case friend = 3
    case requestInitiator = 4
    case ignored = 5
    case ignoredFriend = 6
    case suggestedFriend = 7

    public init(rawCValue: rs_friend_relationship_t) {
        self = FriendRelationship(rawValue: rawCValue) ?? .none
    }
}

public enum FriendAction: UInt32, Sendable, Equatable, Hashable {
    case add = 1
    case remove = 2
    case block = 3
    case unblock = 4
    case acceptRequest = 5
    case declineRequest = 6

    public init(rawCValue: rs_friend_action_t) {
        self = FriendAction(rawValue: rawCValue) ?? .add
    }
}

public enum PrivacyLevel: UInt32, Sendable, Equatable, Hashable {
    case unknown = 0
    case `public` = 1
    case friendsOnly = 2
    case `private` = 3

    public init(rawCValue: rs_privacy_level_t) {
        self = PrivacyLevel(rawValue: rawCValue) ?? .unknown
    }
}

public enum ChatMessageState: UInt32, Sendable, Equatable, Hashable {
    case serverConfirmed = 0
    case sending = 1
    case unconfirmed = 2
    case failed = 3

    public init(rawCValue: rs_chat_msg_state_t) {
        self = ChatMessageState(rawValue: rawCValue) ?? .unconfirmed
    }
}

public enum InviteKind: UInt32, Sendable, Equatable, Hashable {
    case game = 0
    case lobby = 1

    public init(rawCValue: rs_invite_kind_t) {
        self = InviteKind(rawValue: rawCValue) ?? .game
    }
}

public enum Platform: UInt32, Sendable, Equatable, Hashable {
    case unknown = 0
    case windows = 1
    case macos = 2
    case linux = 3

    public init(rawCValue: rs_platform_t) {
        self = Platform(rawValue: rawCValue) ?? .unknown
    }
}

public struct PlatformMask: OptionSet, Sendable, Equatable, Hashable {
    public let rawValue: UInt32

    public init(rawValue: UInt32) {
        self.rawValue = rawValue
    }

    public static let windows = PlatformMask(rawValue: 1 << RS_PLATFORM_WINDOWS)
    public static let macos = PlatformMask(rawValue: 1 << RS_PLATFORM_MACOS)
    public static let linux = PlatformMask(rawValue: 1 << RS_PLATFORM_LINUX)
}

public enum Architecture: UInt32, Sendable, Equatable, Hashable {
    case unknown = 0
    case x86 = 1
    case x86_64 = 2
    case arm64 = 3
    case arm64ec = 4

    public init(rawCValue: rs_arch_t) {
        self = Architecture(rawValue: rawCValue) ?? .unknown
    }
}

public enum LibraryItemKind: UInt32, Sendable, Equatable, Hashable {
    case unknown = 0
    case game = 1
    case demo = 2
    case application = 3
    case dlc = 4
    case tool = 5
    case runtime = 6
    case support = 7

    public init(rawCValue: rs_library_kind_t) {
        self = LibraryItemKind(rawValue: rawCValue) ?? .unknown
    }
}

// MARK: - Configuration & Requests

public struct RuntimeConfiguration: Sendable, Equatable {
    public var dataRootPath: String?
    public var deviceFriendlyName: String?
    public var transportMode: TransportMode
    public var logLevel: LogLevel
    public var flags: UInt32

    public init(
        dataRootPath: String? = nil,
        deviceFriendlyName: String? = "Ready for macOS",
        transportMode: TransportMode = .direct,
        logLevel: LogLevel = .warn,
        flags: UInt32 = 0
    ) {
        self.dataRootPath = dataRootPath
        self.deviceFriendlyName = deviceFriendlyName
        self.transportMode = transportMode
        self.logLevel = logLevel
        self.flags = flags
    }
}

public struct SessionConfiguration: Sendable, Equatable {
    public var profileUUID: UUID
    public var generationUUID: UUID
    public var loginID: UInt32
    public var heartbeatIntervalSec: UInt32
    public var requestTimeoutSec: UInt32
    public var flags: UInt32
    public var cacheDirPath: String?
    public var ipcSocketPath: String?

    public init(
        profileUUID: UUID,
        generationUUID: UUID = UUID(),
        loginID: UInt32 = 0,
        heartbeatIntervalSec: UInt32 = 15,
        requestTimeoutSec: UInt32 = 30,
        flags: UInt32 = 0,
        cacheDirPath: String? = nil,
        ipcSocketPath: String? = nil
    ) {
        self.profileUUID = profileUUID
        self.generationUUID = generationUUID
        self.loginID = loginID
        self.heartbeatIntervalSec = heartbeatIntervalSec
        self.requestTimeoutSec = requestTimeoutSec
        self.flags = flags
        self.cacheDirPath = cacheDirPath
        self.ipcSocketPath = ipcSocketPath
    }
}

public struct InstallPlanRequest: Sendable, Equatable {
    public var appID: UInt32
    public var platform: Platform
    public var branch: String?
    public var language: String?
    public var architecture: String?

    public init(
        appID: UInt32,
        platform: Platform = .windows,
        branch: String? = nil,
        language: String? = nil,
        architecture: String? = nil
    ) {
        self.appID = appID
        self.platform = platform
        self.branch = branch
        self.language = language
        self.architecture = architecture
    }
}

// MARK: - Auth & Session Snapshots

public enum AuthChallenge: Sendable, Equatable {
    case qr(requestID: UInt64, url: String)
    case guardCode(
        requestID: UInt64,
        method: GuardMethod,
        previousIncorrect: Bool,
        challengeID: String,
        instructions: String
    )
}

public struct AccountInfo: Sendable, Equatable {
    public let steamID: UInt64
    public let personaState: PersonaState
    public let accountName: String
    public let displayName: String

    public init(
        steamID: UInt64,
        personaState: PersonaState,
        accountName: String,
        displayName: String
    ) {
        self.steamID = steamID
        self.personaState = personaState
        self.accountName = accountName
        self.displayName = displayName
    }

    internal init(cValue: rs_account_info_t) {
        self.steamID = cValue.steam_id
        self.personaState = PersonaState(rawCValue: cValue.persona_state)
        self.accountName = decodeFixedCString(cValue.account_name)
        self.displayName = decodeFixedCString(cValue.display_name)
    }
}

public struct ConnectResult: Sendable, Equatable {
    public let account: AccountInfo?
    public let alreadyOnline: Bool

    public init(account: AccountInfo?, alreadyOnline: Bool) {
        self.account = account
        self.alreadyOnline = alreadyOnline
    }
}

public struct PlayingSession: Sendable, Equatable {
    public let playingBlocked: Bool
    public let playingAppID: UInt32

    public init(playingBlocked: Bool, playingAppID: UInt32) {
        self.playingBlocked = playingBlocked
        self.playingAppID = playingAppID
    }

    internal init(cValue: rs_playing_session_t) {
        self.playingBlocked = cValue.playing_blocked
        self.playingAppID = cValue.playing_app_id
    }
}

public struct FriendInfo: Sendable, Equatable, Identifiable {
    public var id: UInt64 { steamID }
    public let steamID: UInt64
    public let personaState: PersonaState
    public let relationship: FriendRelationship
    public let gameAppID: UInt32
    public let displayName: String
    public let gameName: String
    public let avatarHash: String

    public init(
        steamID: UInt64,
        personaState: PersonaState,
        relationship: FriendRelationship,
        gameAppID: UInt32,
        displayName: String,
        gameName: String,
        avatarHash: String
    ) {
        self.steamID = steamID
        self.personaState = personaState
        self.relationship = relationship
        self.gameAppID = gameAppID
        self.displayName = displayName
        self.gameName = gameName
        self.avatarHash = avatarHash
    }

    internal init(cValue: rs_friend_info_t) {
        self.steamID = cValue.steam_id
        self.personaState = PersonaState(rawCValue: cValue.persona_state)
        self.relationship = FriendRelationship(rawCValue: cValue.relationship)
        self.gameAppID = cValue.game_app_id
        self.displayName = decodeFixedCString(cValue.display_name)
        self.gameName = decodeFixedCString(cValue.game_name)
        self.avatarHash = decodeFixedCString(cValue.avatar_hash)
    }
}

public struct FriendsSnapshot: Sendable, Equatable {
    public let totalCount: UInt32
    public let offset: UInt32
    public let nextOffset: UInt32
    public let hasMore: Bool
    public let friends: [FriendInfo]

    public init(
        totalCount: UInt32,
        offset: UInt32,
        nextOffset: UInt32,
        hasMore: Bool,
        friends: [FriendInfo]
    ) {
        self.totalCount = totalCount
        self.offset = offset
        self.nextOffset = nextOffset
        self.hasMore = hasMore
        self.friends = friends
    }

    internal init(cValue: rs_friends_snapshot_t) {
        self.totalCount = cValue.total_count
        self.offset = cValue.offset
        self.nextOffset = cValue.next_offset
        self.hasMore = cValue.has_more
        if let ptr = cValue.friends, cValue.count > 0 {
            let buffer = UnsafeBufferPointer(start: ptr, count: Int(cValue.count))
            self.friends = buffer.map(FriendInfo.init(cValue:))
        } else {
            self.friends = []
        }
    }
}

public struct GameInvite: Sendable, Equatable, Identifiable {
    public var id: String { inviteID }
    public let inviteID: String
    public let friendSteamID: UInt64
    public let appID: UInt32
    public let kind: InviteKind
    public let receivedAtUnix: Int64
    public let lobbyID: UInt64
    public let connectString: String

    public init(
        inviteID: String,
        friendSteamID: UInt64,
        appID: UInt32,
        kind: InviteKind,
        receivedAtUnix: Int64,
        lobbyID: UInt64,
        connectString: String
    ) {
        self.inviteID = inviteID
        self.friendSteamID = friendSteamID
        self.appID = appID
        self.kind = kind
        self.receivedAtUnix = receivedAtUnix
        self.lobbyID = lobbyID
        self.connectString = connectString
    }

    internal init(cValue: rs_game_invite_t) {
        self.inviteID = decodeFixedCString(cValue.invite_id)
        self.friendSteamID = cValue.friend_steam_id
        self.appID = cValue.app_id
        self.kind = InviteKind(rawCValue: cValue.kind)
        self.receivedAtUnix = cValue.received_at_unix
        self.lobbyID = cValue.lobby_id
        self.connectString = decodeFixedCString(cValue.connect_string)
    }
}

public struct SessionSnapshot: Sendable, Equatable {
    public let connectionState: ConnectionState
    public let resultContext: ConnectionResultContext
    public let lastSteamEResult: UInt32
    public let sessionEpoch: UInt64
    public let retryAfterSec: Double
    public let backendSessionReady: Bool
    public let reason: String
    public let account: AccountInfo?
    public let playingSession: PlayingSession?
    public let friends: [FriendInfo]
    public let invites: [GameInvite]

    public init(
        connectionState: ConnectionState,
        resultContext: ConnectionResultContext,
        lastSteamEResult: UInt32,
        sessionEpoch: UInt64,
        retryAfterSec: Double,
        backendSessionReady: Bool,
        reason: String,
        account: AccountInfo?,
        playingSession: PlayingSession?,
        friends: [FriendInfo],
        invites: [GameInvite]
    ) {
        self.connectionState = connectionState
        self.resultContext = resultContext
        self.lastSteamEResult = lastSteamEResult
        self.sessionEpoch = sessionEpoch
        self.retryAfterSec = retryAfterSec
        self.backendSessionReady = backendSessionReady
        self.reason = reason
        self.account = account
        self.playingSession = playingSession
        self.friends = friends
        self.invites = invites
    }

    internal init(cValue: rs_session_snapshot_t) {
        self.connectionState = ConnectionState(rawCValue: cValue.connection_state)
        self.resultContext = ConnectionResultContext(rawCValue: cValue.result_context)
        self.lastSteamEResult = cValue.last_steam_eresult
        self.sessionEpoch = cValue.session_epoch
        self.retryAfterSec = cValue.retry_after_sec
        self.backendSessionReady = cValue.backend_session_ready
        self.reason = decodeFixedCString(cValue.reason)
        self.account = cValue.has_account ? AccountInfo(cValue: cValue.account) : nil
        self.playingSession = cValue.has_playing_session ? PlayingSession(cValue: cValue.playing_session) : nil
        if let ptr = cValue.friends, cValue.friend_count > 0 {
            self.friends = UnsafeBufferPointer(start: ptr, count: Int(cValue.friend_count)).map(FriendInfo.init(cValue:))
        } else {
            self.friends = []
        }
        if let ptr = cValue.invites, cValue.invite_count > 0 {
            self.invites = UnsafeBufferPointer(start: ptr, count: Int(cValue.invite_count)).map(GameInvite.init(cValue:))
        } else {
            self.invites = []
        }
    }
}

// MARK: - Launch, Install Plan & Library

public struct LaunchEntry: Sendable, Equatable {
    public let executable: String?
    public let arguments: String?
    public let workingDir: String?
    public let launchType: String?
    public let description: String?
    public let osList: String?
    public let osArch: String?

    public init(
        executable: String?,
        arguments: String?,
        workingDir: String?,
        launchType: String?,
        description: String?,
        osList: String?,
        osArch: String?
    ) {
        self.executable = executable
        self.arguments = arguments
        self.workingDir = workingDir
        self.launchType = launchType
        self.description = description
        self.osList = osList
        self.osArch = osArch
    }

    internal init(cValue: rs_launch_entry_t) {
        self.executable = copyCString(cValue.executable)
        self.arguments = copyCString(cValue.arguments)
        self.workingDir = copyCString(cValue.working_dir)
        self.launchType = copyCString(cValue.launch_type)
        self.description = copyCString(cValue.description)
        self.osList = copyCString(cValue.os_list)
        self.osArch = copyCString(cValue.os_arch)
    }
}

public struct SelectedDepot: Sendable, Equatable {
    public let depotID: UInt32
    public let sourceAppID: UInt32
    public let manifestID: UInt64
    public let downloadBytes: UInt64
    public let installedBytes: UInt64

    public init(
        depotID: UInt32,
        sourceAppID: UInt32,
        manifestID: UInt64,
        downloadBytes: UInt64,
        installedBytes: UInt64
    ) {
        self.depotID = depotID
        self.sourceAppID = sourceAppID
        self.manifestID = manifestID
        self.downloadBytes = downloadBytes
        self.installedBytes = installedBytes
    }

    internal init(cValue: rs_selected_depot_t) {
        self.depotID = cValue.depot_id
        self.sourceAppID = cValue.source_app_id
        self.manifestID = cValue.manifest_id
        self.downloadBytes = cValue.download_bytes
        self.installedBytes = cValue.installed_bytes
    }
}

public struct InstallPlan: Sendable, Equatable {
    public let appID: UInt32
    public let platform: Platform
    public let branch: String
    public let language: String
    public let architecture: String
    public let downloadBytes: UInt64?
    public let installedBytes: UInt64?
    public let requiredBytes: UInt64?
    public let verified: Bool
    public let available: Bool
    public let launchMetadataAvailable: Bool
    public let status: String
    public let reason: String
    public let fingerprintSHA256: String
    public let depots: [SelectedDepot]
    public let launchEntries: [LaunchEntry]

    public init(
        appID: UInt32,
        platform: Platform,
        branch: String,
        language: String,
        architecture: String,
        downloadBytes: UInt64?,
        installedBytes: UInt64?,
        requiredBytes: UInt64?,
        verified: Bool,
        available: Bool,
        launchMetadataAvailable: Bool,
        status: String,
        reason: String,
        fingerprintSHA256: String,
        depots: [SelectedDepot],
        launchEntries: [LaunchEntry]
    ) {
        self.appID = appID
        self.platform = platform
        self.branch = branch
        self.language = language
        self.architecture = architecture
        self.downloadBytes = downloadBytes
        self.installedBytes = installedBytes
        self.requiredBytes = requiredBytes
        self.verified = verified
        self.available = available
        self.launchMetadataAvailable = launchMetadataAvailable
        self.status = status
        self.reason = reason
        self.fingerprintSHA256 = fingerprintSHA256
        self.depots = depots
        self.launchEntries = launchEntries
    }

    internal init(cValue: rs_install_plan_t) {
        self.appID = cValue.app_id
        self.platform = Platform(rawCValue: cValue.platform)
        self.branch = decodeFixedCString(cValue.branch)
        self.language = decodeFixedCString(cValue.language)
        self.architecture = decodeFixedCString(cValue.architecture)
        self.downloadBytes = cValue.has_download_bytes ? cValue.download_bytes : nil
        self.installedBytes = cValue.has_installed_bytes ? cValue.installed_bytes : nil
        self.requiredBytes = cValue.has_required_bytes ? cValue.required_bytes : nil
        self.verified = cValue.verified
        self.available = cValue.available
        self.launchMetadataAvailable = cValue.launch_metadata_available
        self.status = decodeFixedCString(cValue.status)
        self.reason = decodeFixedCString(cValue.reason)
        self.fingerprintSHA256 = decodeFixedCString(cValue.fingerprint_sha256)
        if let ptr = cValue.depots, cValue.depot_count > 0 {
            self.depots = UnsafeBufferPointer(start: ptr, count: Int(cValue.depot_count)).map(SelectedDepot.init(cValue:))
        } else {
            self.depots = []
        }
        if let ptr = cValue.launch_entries, cValue.launch_count > 0 {
            self.launchEntries = UnsafeBufferPointer(start: ptr, count: Int(cValue.launch_count)).map(LaunchEntry.init(cValue:))
        } else {
            self.launchEntries = []
        }
    }
}

public struct LibraryItem: Sendable, Equatable, Identifiable {
    public var id: UInt32 { appID }
    public let appID: UInt32
    public let libraryKind: LibraryItemKind
    public let platformsMask: PlatformMask
    public let lastPlayedUnix: UInt32
    public let playtimeMinutes: UInt32
    public let licensePackageMember: Bool
    public let licenseMembershipComplete: Bool
    public let ownedGameListAvailable: Bool
    public let ownedGameListed: Bool
    public let contentInfoUnavailable: Bool
    public let descriptionUnavailable: Bool
    public let artworkFallbacksUnverified: Bool
    public let title: String?
    public let shortDescription: String?
    public let description: String?
    public let releaseDate: String?
    public let storeURL: String?
    public let iconURL: String?
    public let capsuleURL: String?
    public let heroURL: String?
    public let bannerURL: String?
    public let contentType: String?
    public let classificationSource: String?
    public let membershipSource: String?
    public let developers: [String]
    public let publishers: [String]
    public let launchEntries: [LaunchEntry]
    public let windowsSizeOverview: InstallPlan?
    public let macosSizeOverview: InstallPlan?

    public init(
        appID: UInt32,
        libraryKind: LibraryItemKind,
        platformsMask: PlatformMask,
        lastPlayedUnix: UInt32,
        playtimeMinutes: UInt32,
        licensePackageMember: Bool,
        licenseMembershipComplete: Bool,
        ownedGameListAvailable: Bool,
        ownedGameListed: Bool,
        contentInfoUnavailable: Bool,
        descriptionUnavailable: Bool,
        artworkFallbacksUnverified: Bool,
        title: String?,
        shortDescription: String?,
        description: String?,
        releaseDate: String?,
        storeURL: String?,
        iconURL: String?,
        capsuleURL: String?,
        heroURL: String?,
        bannerURL: String?,
        contentType: String?,
        classificationSource: String?,
        membershipSource: String?,
        developers: [String],
        publishers: [String],
        launchEntries: [LaunchEntry],
        windowsSizeOverview: InstallPlan?,
        macosSizeOverview: InstallPlan?
    ) {
        self.appID = appID
        self.libraryKind = libraryKind
        self.platformsMask = platformsMask
        self.lastPlayedUnix = lastPlayedUnix
        self.playtimeMinutes = playtimeMinutes
        self.licensePackageMember = licensePackageMember
        self.licenseMembershipComplete = licenseMembershipComplete
        self.ownedGameListAvailable = ownedGameListAvailable
        self.ownedGameListed = ownedGameListed
        self.contentInfoUnavailable = contentInfoUnavailable
        self.descriptionUnavailable = descriptionUnavailable
        self.artworkFallbacksUnverified = artworkFallbacksUnverified
        self.title = title
        self.shortDescription = shortDescription
        self.description = description
        self.releaseDate = releaseDate
        self.storeURL = storeURL
        self.iconURL = iconURL
        self.capsuleURL = capsuleURL
        self.heroURL = heroURL
        self.bannerURL = bannerURL
        self.contentType = contentType
        self.classificationSource = classificationSource
        self.membershipSource = membershipSource
        self.developers = developers
        self.publishers = publishers
        self.launchEntries = launchEntries
        self.windowsSizeOverview = windowsSizeOverview
        self.macosSizeOverview = macosSizeOverview
    }

    internal init(cValue: rs_library_game_t) {
        self.appID = cValue.app_id
        self.libraryKind = LibraryItemKind(rawCValue: cValue.library_kind)
        self.platformsMask = PlatformMask(rawValue: cValue.platforms_mask)
        self.lastPlayedUnix = cValue.last_played_unix
        self.playtimeMinutes = cValue.playtime_minutes
        self.licensePackageMember = cValue.license_package_member
        self.licenseMembershipComplete = cValue.license_membership_complete
        self.ownedGameListAvailable = cValue.owned_game_list_available
        self.ownedGameListed = cValue.owned_game_listed
        self.contentInfoUnavailable = cValue.content_info_unavailable
        self.descriptionUnavailable = cValue.description_unavailable
        self.artworkFallbacksUnverified = cValue.artwork_fallbacks_unverified
        self.title = copyCString(cValue.title)
        self.shortDescription = copyCString(cValue.short_description)
        self.description = copyCString(cValue.description)
        self.releaseDate = copyCString(cValue.release_date)
        self.storeURL = copyCString(cValue.store_url)
        self.iconURL = copyCString(cValue.icon_url)
        self.capsuleURL = copyCString(cValue.capsule_url)
        self.heroURL = copyCString(cValue.hero_url)
        self.bannerURL = copyCString(cValue.banner_url)
        self.contentType = copyCString(cValue.content_type)
        self.classificationSource = copyCString(cValue.classification_source)
        self.membershipSource = copyCString(cValue.membership_source)
        self.developers = copyCStringArray(cValue.developers, count: cValue.developer_count)
        self.publishers = copyCStringArray(cValue.publishers, count: cValue.publisher_count)
        if let ptr = cValue.launch_entries, cValue.launch_count > 0 {
            self.launchEntries = UnsafeBufferPointer(start: ptr, count: Int(cValue.launch_count)).map(LaunchEntry.init(cValue:))
        } else {
            self.launchEntries = []
        }
        self.windowsSizeOverview = cValue.windows_size_overview.map { InstallPlan(cValue: $0.pointee) }
        self.macosSizeOverview = cValue.macos_size_overview.map { InstallPlan(cValue: $0.pointee) }
    }
}

public struct LibrarySnapshot: Sendable, Equatable {
    public let totalGames: UInt32
    public let pageIndex: UInt32
    public let isFinalPage: Bool
    public let licenseMembershipComplete: Bool
    public let games: [LibraryItem]

    public init(
        totalGames: UInt32,
        pageIndex: UInt32,
        isFinalPage: Bool,
        licenseMembershipComplete: Bool,
        games: [LibraryItem]
    ) {
        self.totalGames = totalGames
        self.pageIndex = pageIndex
        self.isFinalPage = isFinalPage
        self.licenseMembershipComplete = licenseMembershipComplete
        self.games = games
    }

    internal init(cValue: rs_library_snapshot_t) {
        self.totalGames = cValue.total_games
        self.pageIndex = cValue.page_index
        self.isFinalPage = cValue.is_final_page
        self.licenseMembershipComplete = cValue.license_membership_complete
        if let ptr = cValue.games, cValue.game_count > 0 {
            self.games = UnsafeBufferPointer(start: ptr, count: Int(cValue.game_count)).map(LibraryItem.init(cValue:))
        } else {
            self.games = []
        }
    }
}

public struct CatalogDetails: Sendable, Equatable {
    public let appID: UInt32
    public let libraryKind: LibraryItemKind
    public let platformsMask: PlatformMask
    public let achievementsCount: UInt32
    public let windowsMinStorageBytes: UInt64
    public let macosMinStorageBytes: UInt64
    public let metadataComplete: Bool
    public let contentInfoUnavailable: Bool
    public let descriptionUnavailable: Bool
    public let clientCacheBypassed: Bool
    public let title: String?
    public let shortDescription: String?
    public let description: String?
    public let supportedLanguages: String?
    public let releaseDate: String?
    public let storeURL: String?
    public let iconURL: String?
    public let capsuleURL: String?
    public let heroURL: String?
    public let bannerURL: String?
    public let contentType: String?
    public let developers: [String]
    public let publishers: [String]
    public let genres: [String]
    public let categories: [String]

    public init(
        appID: UInt32,
        libraryKind: LibraryItemKind,
        platformsMask: PlatformMask,
        achievementsCount: UInt32,
        windowsMinStorageBytes: UInt64,
        macosMinStorageBytes: UInt64,
        metadataComplete: Bool,
        contentInfoUnavailable: Bool,
        descriptionUnavailable: Bool,
        clientCacheBypassed: Bool,
        title: String?,
        shortDescription: String?,
        description: String?,
        supportedLanguages: String?,
        releaseDate: String?,
        storeURL: String?,
        iconURL: String?,
        capsuleURL: String?,
        heroURL: String?,
        bannerURL: String?,
        contentType: String?,
        developers: [String],
        publishers: [String],
        genres: [String],
        categories: [String]
    ) {
        self.appID = appID
        self.libraryKind = libraryKind
        self.platformsMask = platformsMask
        self.achievementsCount = achievementsCount
        self.windowsMinStorageBytes = windowsMinStorageBytes
        self.macosMinStorageBytes = macosMinStorageBytes
        self.metadataComplete = metadataComplete
        self.contentInfoUnavailable = contentInfoUnavailable
        self.descriptionUnavailable = descriptionUnavailable
        self.clientCacheBypassed = clientCacheBypassed
        self.title = title
        self.shortDescription = shortDescription
        self.description = description
        self.supportedLanguages = supportedLanguages
        self.releaseDate = releaseDate
        self.storeURL = storeURL
        self.iconURL = iconURL
        self.capsuleURL = capsuleURL
        self.heroURL = heroURL
        self.bannerURL = bannerURL
        self.contentType = contentType
        self.developers = developers
        self.publishers = publishers
        self.genres = genres
        self.categories = categories
    }

    internal init(cValue: rs_catalog_details_t) {
        self.appID = cValue.app_id
        self.libraryKind = LibraryItemKind(rawCValue: cValue.library_kind)
        self.platformsMask = PlatformMask(rawValue: cValue.platforms_mask)
        self.achievementsCount = cValue.achievements_count
        self.windowsMinStorageBytes = cValue.windows_min_storage_bytes
        self.macosMinStorageBytes = cValue.macos_min_storage_bytes
        self.metadataComplete = cValue.metadata_complete
        self.contentInfoUnavailable = cValue.content_info_unavailable
        self.descriptionUnavailable = cValue.description_unavailable
        self.clientCacheBypassed = cValue.client_cache_bypassed
        self.title = copyCString(cValue.title)
        self.shortDescription = copyCString(cValue.short_description)
        self.description = copyCString(cValue.description)
        self.supportedLanguages = copyCString(cValue.supported_languages)
        self.releaseDate = copyCString(cValue.release_date)
        self.storeURL = copyCString(cValue.store_url)
        self.iconURL = copyCString(cValue.icon_url)
        self.capsuleURL = copyCString(cValue.capsule_url)
        self.heroURL = copyCString(cValue.hero_url)
        self.bannerURL = copyCString(cValue.banner_url)
        self.contentType = copyCString(cValue.content_type)
        self.developers = copyCStringArray(cValue.developers, count: cValue.developer_count)
        self.publishers = copyCStringArray(cValue.publishers, count: cValue.publisher_count)
        self.genres = copyCStringArray(cValue.genres, count: cValue.genre_count)
        self.categories = copyCStringArray(cValue.categories, count: cValue.category_count)
    }
}

public struct GameAuthResult: Sendable, Equatable {
    public let appID: UInt32
    public let steamEResult: UInt32
    public let steamID: UInt64
    public let authorized: Bool
    public let ownershipTicketReceived: Bool
    public let appMatched: Bool
    public let steamIDPresent: Bool
    public let backendSessionReady: Bool
    public let ticketSHA256: String
    public let stage: String

    public init(
        appID: UInt32,
        steamEResult: UInt32,
        steamID: UInt64,
        authorized: Bool,
        ownershipTicketReceived: Bool,
        appMatched: Bool,
        steamIDPresent: Bool,
        backendSessionReady: Bool,
        ticketSHA256: String,
        stage: String
    ) {
        self.appID = appID
        self.steamEResult = steamEResult
        self.steamID = steamID
        self.authorized = authorized
        self.ownershipTicketReceived = ownershipTicketReceived
        self.appMatched = appMatched
        self.steamIDPresent = steamIDPresent
        self.backendSessionReady = backendSessionReady
        self.ticketSHA256 = ticketSHA256
        self.stage = stage
    }

    internal init(cValue: rs_game_auth_result_t) {
        self.appID = cValue.app_id
        self.steamEResult = cValue.steam_eresult
        self.steamID = cValue.steam_id
        self.authorized = cValue.authorized
        self.ownershipTicketReceived = cValue.ownership_ticket_received
        self.appMatched = cValue.app_matched
        self.steamIDPresent = cValue.steam_id_present
        self.backendSessionReady = cValue.backend_session_ready
        self.ticketSHA256 = decodeFixedCString(cValue.ticket_sha256)
        self.stage = decodeFixedCString(cValue.stage)
    }
}

// MARK: - Social & Achievements

public struct PrivacySettings: Sendable, Equatable {
    public let profilePrivacy: PrivacyLevel
    public let gameDetailsPrivacy: PrivacyLevel
    public let playtimePrivacy: PrivacyLevel
    public let profilePrivacyKnown: Bool
    public let gameDetailsPrivacyKnown: Bool
    public let playtimePrivacyKnown: Bool

    public init(
        profilePrivacy: PrivacyLevel,
        gameDetailsPrivacy: PrivacyLevel,
        playtimePrivacy: PrivacyLevel,
        profilePrivacyKnown: Bool,
        gameDetailsPrivacyKnown: Bool,
        playtimePrivacyKnown: Bool
    ) {
        self.profilePrivacy = profilePrivacy
        self.gameDetailsPrivacy = gameDetailsPrivacy
        self.playtimePrivacy = playtimePrivacy
        self.profilePrivacyKnown = profilePrivacyKnown
        self.gameDetailsPrivacyKnown = gameDetailsPrivacyKnown
        self.playtimePrivacyKnown = playtimePrivacyKnown
    }

    internal init(cValue: rs_privacy_settings_t) {
        self.profilePrivacy = PrivacyLevel(rawCValue: cValue.profile_privacy)
        self.gameDetailsPrivacy = PrivacyLevel(rawCValue: cValue.game_details_privacy)
        self.playtimePrivacy = PrivacyLevel(rawCValue: cValue.playtime_privacy)
        self.profilePrivacyKnown = cValue.profile_privacy_known
        self.gameDetailsPrivacyKnown = cValue.game_details_privacy_known
        self.playtimePrivacyKnown = cValue.playtime_privacy_known
    }
}

public struct PresenceDetails: Sendable, Equatable {
    public let privateDataAvailable: Bool
    public let gameIsPrivate: Bool
    public let gameNamePresent: Bool
    public let richPresencePresent: Bool
    public let personaState: PersonaState
    public let personaStateFlags: UInt32
    public let gameOSType: Int32
    public let gameID: UInt64

    public init(
        privateDataAvailable: Bool,
        gameIsPrivate: Bool,
        gameNamePresent: Bool,
        richPresencePresent: Bool,
        personaState: PersonaState,
        personaStateFlags: UInt32,
        gameOSType: Int32,
        gameID: UInt64
    ) {
        self.privateDataAvailable = privateDataAvailable
        self.gameIsPrivate = gameIsPrivate
        self.gameNamePresent = gameNamePresent
        self.richPresencePresent = richPresencePresent
        self.personaState = personaState
        self.personaStateFlags = personaStateFlags
        self.gameOSType = gameOSType
        self.gameID = gameID
    }

    internal init(cValue: rs_presence_details_t) {
        self.privateDataAvailable = cValue.private_data_available
        self.gameIsPrivate = cValue.game_is_private
        self.gameNamePresent = cValue.game_name_present
        self.richPresencePresent = cValue.rich_presence_present
        self.personaState = PersonaState(rawCValue: cValue.persona_state)
        self.personaStateFlags = cValue.persona_state_flags
        self.gameOSType = cValue.game_os_type
        self.gameID = cValue.game_id
    }
}

public struct SocialMutationResult: Sendable, Equatable {
    public let action: FriendAction
    public let steamEResult: UInt32
    public let targetSteamID: UInt64
    public let serverAcknowledged: Bool
    public let requestSent: Bool
    public let pending: Bool
    public let status: String

    public init(
        action: FriendAction,
        steamEResult: UInt32,
        targetSteamID: UInt64,
        serverAcknowledged: Bool,
        requestSent: Bool,
        pending: Bool,
        status: String
    ) {
        self.action = action
        self.steamEResult = steamEResult
        self.targetSteamID = targetSteamID
        self.serverAcknowledged = serverAcknowledged
        self.requestSent = requestSent
        self.pending = pending
        self.status = status
    }

    internal init(cValue: rs_social_mutation_result_t) {
        self.action = FriendAction(rawCValue: cValue.action)
        self.steamEResult = cValue.steam_eresult
        self.targetSteamID = cValue.target_steam_id
        self.serverAcknowledged = cValue.server_acknowledged
        self.requestSent = cValue.request_sent
        self.pending = cValue.pending
        self.status = decodeFixedCString(cValue.status)
    }
}

public struct ChatMessage: Sendable, Equatable, Identifiable {
    public var id: String { messageID }
    public let friendSteamID: UInt64
    public let senderSteamID: UInt64
    public let timestampUnix: UInt32
    public let ordinal: UInt32
    public let state: ChatMessageState
    public let outgoing: Bool
    public let messageID: String
    public let text: String

    public init(
        friendSteamID: UInt64,
        senderSteamID: UInt64,
        timestampUnix: UInt32,
        ordinal: UInt32,
        state: ChatMessageState,
        outgoing: Bool,
        messageID: String,
        text: String
    ) {
        self.friendSteamID = friendSteamID
        self.senderSteamID = senderSteamID
        self.timestampUnix = timestampUnix
        self.ordinal = ordinal
        self.state = state
        self.outgoing = outgoing
        self.messageID = messageID
        self.text = text
    }

    internal init(cValue: rs_chat_message_t) {
        self.friendSteamID = cValue.friend_steam_id
        self.senderSteamID = cValue.sender_steam_id
        self.timestampUnix = cValue.timestamp_unix
        self.ordinal = cValue.ordinal
        self.state = ChatMessageState(rawCValue: cValue.state)
        self.outgoing = cValue.outgoing
        self.messageID = decodeFixedCString(cValue.message_id)
        self.text = String(cString: cValue.text)
    }
}

public struct ChatHistory: Sendable, Equatable {
    public let peerSteamID: UInt64
    public let hasMore: Bool
    public let messages: [ChatMessage]

    public init(peerSteamID: UInt64, hasMore: Bool, messages: [ChatMessage]) {
        self.peerSteamID = peerSteamID
        self.hasMore = hasMore
        self.messages = messages
    }

    internal init(cValue: rs_chat_history_t) {
        self.peerSteamID = cValue.peer_steam_id
        self.hasMore = cValue.has_more
        if let ptr = cValue.messages, cValue.count > 0 {
            self.messages = UnsafeBufferPointer(start: ptr, count: Int(cValue.count)).map(ChatMessage.init(cValue:))
        } else {
            self.messages = []
        }
    }
}

public struct ChatSendResult: Sendable, Equatable {
    public let serverAcknowledged: Bool
    public let recipientRead: Bool
    public let clientMessageID: String
    public let message: ChatMessage

    public init(
        serverAcknowledged: Bool,
        recipientRead: Bool,
        clientMessageID: String,
        message: ChatMessage
    ) {
        self.serverAcknowledged = serverAcknowledged
        self.recipientRead = recipientRead
        self.clientMessageID = clientMessageID
        self.message = message
    }

    internal init(cValue: rs_chat_send_result_t) {
        self.serverAcknowledged = cValue.server_acknowledged
        self.recipientRead = cValue.recipient_read
        self.clientMessageID = decodeFixedCString(cValue.client_message_id)
        self.message = ChatMessage(cValue: cValue.message)
    }
}

public struct RichPresenceEntry: Sendable, Equatable {
    public let friendSteamID: UInt64
    public let appID: UInt32
    public let values: [String: String]

    public init(friendSteamID: UInt64, appID: UInt32, values: [String: String]) {
        self.friendSteamID = friendSteamID
        self.appID = appID
        self.values = values
    }

    internal init(cValue: rs_rich_presence_entry_t) {
        self.friendSteamID = cValue.friend_steam_id
        self.appID = cValue.app_id
        var dict: [String: String] = [:]
        if let ptr = cValue.kvs, cValue.kv_count > 0 {
            dict.reserveCapacity(Int(cValue.kv_count))
            for kv in UnsafeBufferPointer(start: ptr, count: Int(cValue.kv_count)) {
                dict[String(cString: kv.key)] = String(cString: kv.value)
            }
        }
        self.values = dict
    }
}

public struct GameJoinState: Sendable, Equatable {
    public let appID: UInt32
    public let joinAvailable: Bool
    public let responsePending: Bool

    public init(appID: UInt32, joinAvailable: Bool, responsePending: Bool) {
        self.appID = appID
        self.joinAvailable = joinAvailable
        self.responsePending = responsePending
    }

    internal init(cValue: rs_game_join_state_t) {
        self.appID = cValue.app_id
        self.joinAvailable = cValue.join_available
        self.responsePending = cValue.response_pending
    }
}

public struct PrepareJoinResult: Sendable, Equatable {
    public let invite: GameInvite
    public let requiresExplicitLaunch: Bool
    public let deliveredToRunningGame: Bool

    public init(
        invite: GameInvite,
        requiresExplicitLaunch: Bool,
        deliveredToRunningGame: Bool
    ) {
        self.invite = invite
        self.requiresExplicitLaunch = requiresExplicitLaunch
        self.deliveredToRunningGame = deliveredToRunningGame
    }

    internal init(cValue: rs_prepare_join_result_t) {
        self.invite = GameInvite(cValue: cValue.invite)
        self.requiresExplicitLaunch = cValue.requires_explicit_launch
        self.deliveredToRunningGame = cValue.delivered_to_running_game
    }
}

public struct AchievementItem: Sendable, Equatable, Identifiable {
    public var id: UInt32 { key }
    public let key: UInt32
    public let unlockedAtUnix: UInt32?
    public let progress: Double?
    public let hidden: Bool
    public let stateKnown: Bool
    public let unlocked: Bool
    public let internalName: String
    public let name: String
    public let description: String
    public let iconURL: String?
    public let lockedIconURL: String?

    public init(
        key: UInt32,
        unlockedAtUnix: UInt32?,
        progress: Double?,
        hidden: Bool,
        stateKnown: Bool,
        unlocked: Bool,
        internalName: String,
        name: String,
        description: String,
        iconURL: String?,
        lockedIconURL: String?
    ) {
        self.key = key
        self.unlockedAtUnix = unlockedAtUnix
        self.progress = progress
        self.hidden = hidden
        self.stateKnown = stateKnown
        self.unlocked = unlocked
        self.internalName = internalName
        self.name = name
        self.description = description
        self.iconURL = iconURL
        self.lockedIconURL = lockedIconURL
    }

    internal init(cValue: rs_achievement_item_t) {
        self.key = cValue.key
        self.unlockedAtUnix = cValue.has_unlocked_at ? cValue.unlocked_at_unix : nil
        self.progress = cValue.has_progress ? cValue.progress : nil
        self.hidden = cValue.hidden
        self.stateKnown = cValue.state_known
        self.unlocked = cValue.unlocked
        self.internalName = String(cString: cValue.internal_name)
        self.name = String(cString: cValue.name)
        self.description = String(cString: cValue.description)
        self.iconURL = copyCString(cValue.icon_url)
        self.lockedIconURL = copyCString(cValue.locked_icon_url)
    }
}

public struct AchievementsPage: Sendable, Equatable {
    public let appID: UInt32
    public let schemaHash: UInt32
    public let schemaVersion: UInt32
    public let total: UInt32
    public let unlocked: UInt32
    public let offset: UInt32
    public let hasMore: Bool
    public let schemaMatchesState: Bool
    public let personalStateComplete: Bool
    public let readOnly: Bool
    public let language: String
    public let achievements: [AchievementItem]

    public init(
        appID: UInt32,
        schemaHash: UInt32,
        schemaVersion: UInt32,
        total: UInt32,
        unlocked: UInt32,
        offset: UInt32,
        hasMore: Bool,
        schemaMatchesState: Bool,
        personalStateComplete: Bool,
        readOnly: Bool,
        language: String,
        achievements: [AchievementItem]
    ) {
        self.appID = appID
        self.schemaHash = schemaHash
        self.schemaVersion = schemaVersion
        self.total = total
        self.unlocked = unlocked
        self.offset = offset
        self.hasMore = hasMore
        self.schemaMatchesState = schemaMatchesState
        self.personalStateComplete = personalStateComplete
        self.readOnly = readOnly
        self.language = language
        self.achievements = achievements
    }

    internal init(cValue: rs_achievements_page_t) {
        self.appID = cValue.app_id
        self.schemaHash = cValue.schema_hash
        self.schemaVersion = cValue.schema_version
        self.total = cValue.total
        self.unlocked = cValue.unlocked
        self.offset = cValue.offset
        self.hasMore = cValue.has_more
        self.schemaMatchesState = cValue.schema_matches_state
        self.personalStateComplete = cValue.personal_state_complete
        self.readOnly = cValue.read_only
        self.language = decodeFixedCString(cValue.language)
        if let ptr = cValue.achievements, cValue.count > 0 {
            self.achievements = UnsafeBufferPointer(start: ptr, count: Int(cValue.count)).map(AchievementItem.init(cValue:))
        } else {
            self.achievements = []
        }
    }
}

// MARK: - Steam Cloud

public struct CloudFileInfo: Sendable, Equatable {
    public let sizeBytes: UInt32
    public let modifiedUnix: Int64
    public let name: String
    public let sha1Hex: String

    public init(sizeBytes: UInt32, modifiedUnix: Int64, name: String, sha1Hex: String) {
        self.sizeBytes = sizeBytes
        self.modifiedUnix = modifiedUnix
        self.name = name
        self.sha1Hex = sha1Hex
    }

    internal init(cValue: rs_cloud_file_info_t) {
        self.sizeBytes = cValue.size_bytes
        self.modifiedUnix = cValue.modified_unix
        self.name = String(cString: cValue.name)
        self.sha1Hex = decodeFixedCString(cValue.sha1_hex)
    }
}

public struct CloudListResult: Sendable, Equatable {
    public let appID: UInt32
    public let offset: UInt32
    public let nextOffset: UInt32
    public let hasMore: Bool
    public let files: [CloudFileInfo]

    public init(
        appID: UInt32,
        offset: UInt32,
        nextOffset: UInt32,
        hasMore: Bool,
        files: [CloudFileInfo]
    ) {
        self.appID = appID
        self.offset = offset
        self.nextOffset = nextOffset
        self.hasMore = hasMore
        self.files = files
    }

    internal init(cValue: rs_cloud_list_result_t) {
        self.appID = cValue.app_id
        self.offset = cValue.offset
        self.nextOffset = cValue.next_offset
        self.hasMore = cValue.has_more
        if let ptr = cValue.files, cValue.count > 0 {
            self.files = UnsafeBufferPointer(start: ptr, count: Int(cValue.count)).map(CloudFileInfo.init(cValue:))
        } else {
            self.files = []
        }
    }
}

public struct CloudTransferResult: Sendable, Equatable {
    public let appID: UInt32
    public let bytesTransferred: UInt32
    public let identicalNoop: Bool
    public let newSHA1Hex: String
    public let status: String

    public init(
        appID: UInt32,
        bytesTransferred: UInt32,
        identicalNoop: Bool,
        newSHA1Hex: String,
        status: String
    ) {
        self.appID = appID
        self.bytesTransferred = bytesTransferred
        self.identicalNoop = identicalNoop
        self.newSHA1Hex = newSHA1Hex
        self.status = status
    }

    internal init(cValue: rs_cloud_transfer_result_t) {
        self.appID = cValue.app_id
        self.bytesTransferred = cValue.bytes_transferred
        self.identicalNoop = cValue.identical_noop
        self.newSHA1Hex = decodeFixedCString(cValue.new_sha1_hex)
        self.status = decodeFixedCString(cValue.status)
    }
}
