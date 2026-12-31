// SPDX-License-Identifier: GPL-3.0-only

import Foundation

/// Lifecycle-tracked prepared Steam game session returned by `ReadySteamClient.prepareGame(...)`.
public actor ReadySteamGameSession {
    public enum LifecycleState: String, Sendable, Equatable {
        case prepared
        case running
        case finished
    }

    public nonisolated let appID: UInt32
    public nonisolated let platform: Platform
    public nonisolated let architecture: Architecture
    public nonisolated let authorization: GameAuthResult
    public nonisolated let installPlan: InstallPlan?

    private weak var client: ReadySteamClient?
    private var state: LifecycleState = .prepared

    internal init(
        client: ReadySteamClient,
        appID: UInt32,
        platform: Platform,
        architecture: Architecture,
        authorization: GameAuthResult,
        installPlan: InstallPlan?
    ) {
        self.client = client
        self.appID = appID
        self.platform = platform
        self.architecture = architecture
        self.authorization = authorization
        self.installPlan = installPlan
    }

    public func currentState() -> LifecycleState {
        state
    }

    public func start() async throws {
        switch state {
        case .prepared:
            state = .running
        case .running:
            throw ReadySteamError(code: .busy, detailCode: "game_session_already_running")
        case .finished:
            throw ReadySteamError(code: .notInitialized, detailCode: "game_session_finished")
        }
    }

    public func finish() async throws {
        switch state {
        case .prepared, .running:
            state = .finished
            await client?.clearActiveGameSession(appID: appID)
        case .finished:
            return
        }
    }
}

/// High-level Swift Concurrency facade matching Ready's central session coordinator contract.
public actor ReadySteamClient {
    public nonisolated let runtime: ReadySteamRuntime
    public nonisolated let session: ReadySteamClientSession
    public nonisolated let events: AsyncStream<ReadySteamEvent>

    private var activeGameAppID: UInt32?
    private var shutDown = false

    public init(
        dataRootPath: String? = nil,
        deviceFriendlyName: String = "Ready for macOS",
        transportMode: TransportMode = .direct,
        logLevel: LogLevel = .warn,
        profileUUID: UUID = UUID(),
        generationUUID: UUID = UUID(),
        heartbeatIntervalSec: UInt32 = 15,
        requestTimeoutSec: UInt32 = 120,
        cacheDirPath: String? = nil,
        ipcSocketPath: String? = nil,
        ipcSecret: Data? = nil
    ) throws {
        let resolvedRoot = dataRootPath ?? FileManager.default.temporaryDirectory
            .appendingPathComponent("readysteam-\(profileUUID.uuidString.lowercased())", isDirectory: true)
            .path

        let runtime = try ReadySteamRuntime(
            configuration: RuntimeConfiguration(
                dataRootPath: resolvedRoot,
                deviceFriendlyName: deviceFriendlyName,
                transportMode: transportMode,
                logLevel: logLevel
            )
        )

        let sessionConfig = SessionConfiguration(
            profileUUID: profileUUID,
            generationUUID: generationUUID,
            loginID: 0,
            heartbeatIntervalSec: heartbeatIntervalSec,
            requestTimeoutSec: requestTimeoutSec,
            flags: 0,
            cacheDirPath: cacheDirPath,
            ipcSocketPath: ipcSocketPath
        )

        let session: ReadySteamClientSession
        if transportMode == .ipc {
            guard let ipcSecret else {
                runtime.shutdown()
                throw ReadySteamError(code: .authRequired, detailCode: "ipc_secret_required")
            }
            do {
                session = try ReadySteamClientSession(
                    runtime: runtime,
                    configuration: sessionConfig,
                    ipcSecret: ipcSecret
                )
            } catch {
                runtime.shutdown()
                throw error
            }
        } else {
            do {
                session = try ReadySteamClientSession(
                    runtime: runtime,
                    configuration: sessionConfig
                )
            } catch {
                runtime.shutdown()
                throw error
            }
        }

        self.runtime = runtime
        self.session = session
        self.events = session.events
    }

    public func connect() async throws {
        guard !shutDown else {
            throw ReadySteamError(code: .notInitialized, detailCode: "client_shutdown")
        }
        let snap = try await session.snapshot()
        if snap.connectionState == .online {
            return
        }
        if snap.account != nil {
            _ = try await session.reconnect()
        }
    }

    @discardableResult
    public func connect(username: String, refreshToken: String, loginID: UInt32 = 0) async throws -> ConnectResult {
        guard !shutDown else {
            throw ReadySteamError(code: .notInitialized, detailCode: "client_shutdown")
        }
        return try await session.connect(username: username, refreshToken: refreshToken, loginID: loginID)
    }

    @discardableResult
    public func authenticateWithQR(
        deviceFriendlyName: String? = nil,
        persistentSession: Bool = true
    ) async throws -> AccountInfo? {
        guard !shutDown else {
            throw ReadySteamError(code: .notInitialized, detailCode: "client_shutdown")
        }
        return try await session.beginQRAuth(
            deviceFriendlyName: deviceFriendlyName,
            persistentSession: persistentSession
        )
    }

    @discardableResult
    public func authenticate(
        username: String,
        password: String,
        deviceFriendlyName: String? = nil,
        persistentSession: Bool = true
    ) async throws -> AccountInfo? {
        guard !shutDown else {
            throw ReadySteamError(code: .notInitialized, detailCode: "client_shutdown")
        }
        return try await session.beginCredentialsAuth(
            username: username,
            password: password,
            deviceFriendlyName: deviceFriendlyName,
            persistentSession: persistentSession
        )
    }

    public func submitGuardCode(challengeID: String, code: String) async throws {
        try await session.submitGuardCode(challengeID: challengeID, code: code)
    }

    public func currentAccount() async throws -> AccountInfo? {
        let snap = try await session.snapshot()
        return snap.account
    }

    public func library(
        paged: Bool = false,
        includeFreeSub: Bool = true,
        includePlayedFreeGames: Bool = true,
        language: String? = nil
    ) async throws -> [LibraryItem] {
        let snap = try await session.fetchLibrary(
            paged: paged,
            includeFreeSub: includeFreeSub,
            includePlayedFreeGames: includePlayedFreeGames,
            language: language
        )
        return snap.games
    }

    public func friends(offset: UInt32 = 0, limit: UInt32 = 0) async throws -> [FriendInfo] {
        let snap = try await session.fetchFriends(offset: offset, limit: limit)
        return snap.friends
    }

    public func setPresence(_ personaState: PersonaState) async throws {
        try await session.setPresence(personaState)
    }

    public func prepareGame(
        appID: UInt32,
        platform: Platform = .windows,
        architecture: Architecture = .x86_64
    ) async throws -> ReadySteamGameSession {
        guard !shutDown else {
            throw ReadySteamError(code: .notInitialized, detailCode: "client_shutdown")
        }
        guard appID != 0, platform != .unknown, architecture != .unknown else {
            throw ReadySteamError(code: .invalidArg, detailCode: "invalid_game_target")
        }
        if let activeGameAppID, activeGameAppID != appID {
            throw ReadySteamError(code: .busy, detailCode: "another_game_active")
        }

        let auth = try await session.authorizeGame(appID: appID)
        guard auth.authorized && auth.ownershipTicketReceived else {
            throw ReadySteamError(
                code: .notAuthorized,
                steamEResult: auth.steamEResult,
                detailCode: "ownership_unverified"
            )
        }

        let archString: String
        switch architecture {
        case .x86: archString = "32"
        case .x86_64, .arm64, .arm64ec, .unknown: archString = "64"
        }
        let overview = try? await session.getInstallSizeOverview(
            InstallPlanRequest(
                appID: appID,
                platform: platform,
                branch: "public",
                language: "english",
                architecture: archString
            )
        )

        activeGameAppID = appID
        return ReadySteamGameSession(
            client: self,
            appID: appID,
            platform: platform,
            architecture: architecture,
            authorization: auth,
            installPlan: overview
        )
    }

    public func reconnect() async throws -> ConnectResult {
        try await session.reconnect()
    }

    public func goOffline() async throws {
        try await session.goOffline()
    }

    public func logout(forgetCredentials: Bool = false) async throws {
        try await session.logout(forgetCredentials: forgetCredentials)
    }

    public func shutdown() async {
        guard !shutDown else { return }
        shutDown = true
        activeGameAppID = nil
        await session.shutdown()
        runtime.shutdown()
    }

    internal func clearActiveGameSession(appID: UInt32) {
        if activeGameAppID == appID {
            activeGameAppID = nil
        }
    }
}
