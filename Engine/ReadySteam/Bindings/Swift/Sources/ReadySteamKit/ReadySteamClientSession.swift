// SPDX-License-Identifier: GPL-3.0-only

import Foundation
import ReadySteam

// MARK: - Internal Callback & Lifecycle Boxes

private final class EventStreamBox: @unchecked Sendable {
    let continuation: AsyncStream<ReadySteamEvent>.Continuation

    init(continuation: AsyncStream<ReadySteamEvent>.Continuation) {
        self.continuation = continuation
    }

    func yield(_ event: ReadySteamEvent) {
        continuation.yield(event)
    }

    func finish() {
        continuation.finish()
    }
}

private struct SendableSessionHandle: @unchecked Sendable {
    let raw: rs_session_t
}

private final class SessionLifecycleBox: @unchecked Sendable {
    private let condition = NSCondition()
    private var session: rs_session_t?
    private var retainedEventBox: Unmanaged<EventStreamBox>?
    private var callers = 0

    init(session: rs_session_t, retainedEventBox: Unmanaged<EventStreamBox>) {
        self.session = session
        self.retainedEventBox = retainedEventBox
    }

    /// The ABI handle is valid for this synchronous call, even if shutdown is
    /// requested on another task. The body may call back into Swift.
    func withSession<T>(_ body: (rs_session_t) throws -> T) throws -> T {
        condition.lock()
        guard let session else {
            condition.unlock()
            throw ReadySteamError(code: .notInitialized, detailCode: "session_destroyed")
        }
        callers += 1
        condition.unlock()
        defer {
            condition.lock()
            callers -= 1
            if callers == 0 { condition.broadcast() }
            condition.unlock()
        }
        return try body(session)
    }

    func cancel(_ requestID: rs_request_id_t) {
        _ = try? withSession { rs_request_cancel($0, requestID) }
    }

    func takeForDestroy() -> (SendableSessionHandle, Unmanaged<EventStreamBox>)? {
        condition.lock()
        defer { condition.unlock() }
        guard let session, let retainedEventBox else { return nil }
        self.session = nil
        self.retainedEventBox = nil
        return (SendableSessionHandle(raw: session), retainedEventBox)
    }

    /// Called only on the dedicated lifecycle queue, never from a callback or
    /// on the Swift cooperative executor.
    func waitForCallers() {
        condition.lock()
        defer { condition.unlock() }
        while callers != 0 { condition.wait() }
    }
}

private final class RequestBox<Value: Sendable>: @unchecked Sendable {
    private let lock = NSLock()
    private var continuation: CheckedContinuation<Value, Error>?
    private var lifecycle: SessionLifecycleBox?
    private var requestID: rs_request_id_t = RS_REQUEST_ID_INVALID
    private var cancelled = false
    private var finished = false

    init(continuation: CheckedContinuation<Value, Error>) {
        self.continuation = continuation
    }

    func bind(lifecycle: SessionLifecycleBox, requestID: rs_request_id_t) {
        var shouldCancel = false
        lock.lock()
        if !finished {
            self.lifecycle = lifecycle
            self.requestID = requestID
            shouldCancel = cancelled && requestID != RS_REQUEST_ID_INVALID
        }
        lock.unlock()

        if shouldCancel {
            lifecycle.cancel(requestID)
        }
    }

    func cancel() {
        var target: (SessionLifecycleBox, rs_request_id_t)?
        lock.lock()
        if !finished {
            cancelled = true
            if let lifecycle, requestID != RS_REQUEST_ID_INVALID {
                target = (lifecycle, requestID)
            }
        }
        lock.unlock()

        if let (lifecycle, reqID) = target {
            lifecycle.cancel(reqID)
        }
    }

    func complete(with result: Result<Value, Error>) {
        let cont: CheckedContinuation<Value, Error>?
        lock.lock()
        if finished {
            cont = nil
        } else {
            finished = true
            cont = continuation
            continuation = nil
            lifecycle = nil
        }
        lock.unlock()

        cont?.resume(with: result)
    }
}

private final class PagedLibraryRequestBox: @unchecked Sendable {
    private let lock = NSLock()
    private var continuation: CheckedContinuation<LibrarySnapshot, Error>?
    private var lifecycle: SessionLifecycleBox?
    private var requestID: rs_request_id_t = RS_REQUEST_ID_INVALID
    private var cancelled = false
    private var finished = false
    private var accumulatedGames: [LibraryItem] = []

    init(continuation: CheckedContinuation<LibrarySnapshot, Error>) {
        self.continuation = continuation
    }

    func bind(lifecycle: SessionLifecycleBox, requestID: rs_request_id_t) {
        var shouldCancel = false
        lock.lock()
        if !finished {
            self.lifecycle = lifecycle
            self.requestID = requestID
            shouldCancel = cancelled && requestID != RS_REQUEST_ID_INVALID
        }
        lock.unlock()

        if shouldCancel {
            lifecycle.cancel(requestID)
        }
    }

    func cancel() {
        var target: (SessionLifecycleBox, rs_request_id_t)?
        lock.lock()
        if !finished {
            cancelled = true
            if let lifecycle, requestID != RS_REQUEST_ID_INVALID {
                target = (lifecycle, requestID)
            }
        }
        lock.unlock()

        if let (lifecycle, reqID) = target {
            lifecycle.cancel(reqID)
        }
    }

    func failSynchronously(_ error: ReadySteamError) -> Bool {
        let cont: CheckedContinuation<LibrarySnapshot, Error>?
        let shouldRelease: Bool
        lock.lock()
        if finished {
            cont = nil
            shouldRelease = false
        } else {
            finished = true
            cont = continuation
            continuation = nil
            lifecycle = nil
            accumulatedGames.removeAll(keepingCapacity: false)
            shouldRelease = true
        }
        lock.unlock()

        cont?.resume(throwing: error)
        return shouldRelease
    }

    func handleCallback(result: rs_result_info_t, snapshot: rs_library_snapshot_t?) -> Bool {
        let copiedPage = snapshot.map(LibrarySnapshot.init(cValue:))

        var cont: CheckedContinuation<LibrarySnapshot, Error>?
        var completion: Result<LibrarySnapshot, Error>?
        var shouldRelease = false

        lock.lock()
        if !finished {
            if result.error != RS_OK {
                finished = true
                cont = continuation
                continuation = nil
                lifecycle = nil
                accumulatedGames.removeAll(keepingCapacity: false)
                completion = .failure(ReadySteamError(resultInfo: result))
                shouldRelease = true
            } else if let page = copiedPage {
                if accumulatedGames.isEmpty {
                    accumulatedGames = page.games
                } else {
                    accumulatedGames.append(contentsOf: page.games)
                }
                if page.isFinalPage {
                    let merged = LibrarySnapshot(
                        totalGames: page.totalGames,
                        pageIndex: page.pageIndex,
                        isFinalPage: true,
                        licenseMembershipComplete: page.licenseMembershipComplete,
                        games: accumulatedGames
                    )
                    finished = true
                    cont = continuation
                    continuation = nil
                    lifecycle = nil
                    accumulatedGames.removeAll(keepingCapacity: false)
                    completion = .success(merged)
                    shouldRelease = true
                }
            } else {
                finished = true
                cont = continuation
                continuation = nil
                lifecycle = nil
                accumulatedGames.removeAll(keepingCapacity: false)
                completion = .failure(ReadySteamError(code: .protocolError, detailCode: "missing_library_snapshot"))
                shouldRelease = true
            }
        }
        lock.unlock()

        if let cont, let completion {
            cont.resume(with: completion)
        }
        return shouldRelease
    }
}

private final class LibraryPageStreamBox: @unchecked Sendable {
    private let lock = NSLock()
    private let continuation: AsyncThrowingStream<LibrarySnapshot, Error>.Continuation
    private var lifecycle: SessionLifecycleBox?
    private var requestID: rs_request_id_t = RS_REQUEST_ID_INVALID
    private var cancelled = false
    private var finished = false

    init(continuation: AsyncThrowingStream<LibrarySnapshot, Error>.Continuation) {
        self.continuation = continuation
    }

    func bind(lifecycle: SessionLifecycleBox, requestID: rs_request_id_t) {
        var shouldCancel = false
        lock.lock()
        if !finished {
            self.lifecycle = lifecycle
            self.requestID = requestID
            shouldCancel = cancelled && requestID != RS_REQUEST_ID_INVALID
        }
        lock.unlock()

        if shouldCancel {
            lifecycle.cancel(requestID)
        }
    }

    func cancel() {
        var target: (SessionLifecycleBox, rs_request_id_t)?
        lock.lock()
        if !finished {
            cancelled = true
            if let lifecycle, requestID != RS_REQUEST_ID_INVALID {
                target = (lifecycle, requestID)
            }
        }
        lock.unlock()

        if let (lifecycle, reqID) = target {
            lifecycle.cancel(reqID)
        }
    }

    func failSynchronously(_ error: ReadySteamError) -> Bool {
        let shouldRelease: Bool
        lock.lock()
        if finished {
            shouldRelease = false
        } else {
            finished = true
            lifecycle = nil
            shouldRelease = true
        }
        lock.unlock()

        if shouldRelease {
            continuation.finish(throwing: error)
        }
        return shouldRelease
    }

    func handleCallback(result: rs_result_info_t, snapshot: rs_library_snapshot_t?) -> Bool {
        let copiedPage = snapshot.map(LibrarySnapshot.init(cValue:))
        enum Action {
            case ignore
            case yield(LibrarySnapshot)
            case finish(LibrarySnapshot)
            case fail(ReadySteamError)
        }

        let action: Action
        var shouldRelease = false

        lock.lock()
        if finished {
            action = .ignore
        } else if result.error != RS_OK {
            finished = true
            lifecycle = nil
            shouldRelease = true
            action = .fail(ReadySteamError(resultInfo: result))
        } else if let page = copiedPage {
            if page.isFinalPage {
                finished = true
                lifecycle = nil
                shouldRelease = true
                action = .finish(page)
            } else {
                action = .yield(page)
            }
        } else {
            finished = true
            lifecycle = nil
            shouldRelease = true
            action = .fail(ReadySteamError(code: .protocolError, detailCode: "missing_library_snapshot"))
        }
        lock.unlock()

        switch action {
        case .ignore:
            break
        case .yield(let page):
            continuation.yield(page)
        case .finish(let page):
            continuation.yield(page)
            continuation.finish()
        case .fail(let error):
            continuation.finish(throwing: error)
        }
        return shouldRelease
    }
}

// MARK: - C Trampolines

private let readySteamEventTrampoline: rs_event_callback_t = { eventPtr, userData in
    guard let userData else { return }
    let box = Unmanaged<EventStreamBox>.fromOpaque(userData).takeUnretainedValue()
    if let event = ReadySteamEvent(cEvent: eventPtr.pointee) {
        box.yield(event)
    }
}

private func completeBox<Value: Sendable>(
    _ ctx: UnsafeMutableRawPointer?,
    result: rs_result_info_t,
    buildValue: () -> Value?
) {
    guard let ctx else { return }
    let box = Unmanaged<RequestBox<Value>>.fromOpaque(ctx).takeRetainedValue()
    if result.error != RS_OK {
        box.complete(with: .failure(ReadySteamError(resultInfo: result)))
    } else if let value = buildValue() {
        box.complete(with: .success(value))
    } else {
        box.complete(with: .failure(ReadySteamError(code: .protocolError, detailCode: "missing_callback_payload")))
    }
}

private let statusCallbackTrampoline: rs_status_callback_t = { _, result, ctx in
    completeBox(ctx, result: result.pointee) { () }
}

private let authCallbackTrampoline: rs_auth_callback_t = { _, result, account, ctx in
    guard let ctx else { return }
    let box = Unmanaged<RequestBox<AccountInfo?>>.fromOpaque(ctx).takeRetainedValue()
    if result.pointee.error != RS_OK {
        box.complete(with: .failure(ReadySteamError(resultInfo: result.pointee)))
    } else {
        box.complete(with: .success(account.map { AccountInfo(cValue: $0.pointee) }))
    }
}

private let connectCallbackTrampoline: rs_connect_callback_t = { _, result, account, alreadyOnline, ctx in
    completeBox(ctx, result: result.pointee) {
        ConnectResult(
            account: account.map { AccountInfo(cValue: $0.pointee) },
            alreadyOnline: alreadyOnline
        )
    }
}

private let pagedLibraryCallbackTrampoline: rs_library_callback_t = { _, result, snapshot, ctx in
    guard let ctx else { return }
    let box = Unmanaged<PagedLibraryRequestBox>.fromOpaque(ctx).takeUnretainedValue()
    if box.handleCallback(result: result.pointee, snapshot: snapshot?.pointee) {
        Unmanaged<PagedLibraryRequestBox>.fromOpaque(ctx).release()
    }
}

private let streamLibraryCallbackTrampoline: rs_library_callback_t = { _, result, snapshot, ctx in
    guard let ctx else { return }
    let box = Unmanaged<LibraryPageStreamBox>.fromOpaque(ctx).takeUnretainedValue()
    if box.handleCallback(result: result.pointee, snapshot: snapshot?.pointee) {
        Unmanaged<LibraryPageStreamBox>.fromOpaque(ctx).release()
    }
}

private let catalogCallbackTrampoline: rs_catalog_callback_t = { _, result, details, ctx in
    completeBox(ctx, result: result.pointee) {
        details.map { CatalogDetails(cValue: $0.pointee) }
    }
}

private let gameAuthCallbackTrampoline: rs_game_auth_callback_t = { _, result, authResult, ctx in
    completeBox(ctx, result: result.pointee) {
        authResult.map { GameAuthResult(cValue: $0.pointee) }
    }
}

private let installPlanCallbackTrampoline: rs_install_plan_callback_t = { _, result, plan, ctx in
    completeBox(ctx, result: result.pointee) {
        plan.map { InstallPlan(cValue: $0.pointee) }
    }
}

private let friendsCallbackTrampoline: rs_friends_callback_t = { _, result, friends, ctx in
    completeBox(ctx, result: result.pointee) {
        friends.map { FriendsSnapshot(cValue: $0.pointee) }
    }
}

private let socialMutationCallbackTrampoline: rs_social_mutation_callback_t = { _, result, mutation, ctx in
    completeBox(ctx, result: result.pointee) {
        mutation.map { SocialMutationResult(cValue: $0.pointee) }
    }
}

private let privacyCallbackTrampoline: rs_privacy_callback_t = { _, result, privacy, ctx in
    completeBox(ctx, result: result.pointee) {
        privacy.map { PrivacySettings(cValue: $0.pointee) }
    }
}

private let presenceDetailsCallbackTrampoline: rs_presence_details_callback_t = { _, result, details, ctx in
    completeBox(ctx, result: result.pointee) {
        details.map { PresenceDetails(cValue: $0.pointee) }
    }
}

private let chatHistoryCallbackTrampoline: rs_chat_history_callback_t = { _, result, history, ctx in
    completeBox(ctx, result: result.pointee) {
        history.map { ChatHistory(cValue: $0.pointee) }
    }
}

private let chatSendCallbackTrampoline: rs_chat_send_callback_t = { _, result, sendResult, ctx in
    completeBox(ctx, result: result.pointee) {
        sendResult.map { ChatSendResult(cValue: $0.pointee) }
    }
}

private let joinStateCallbackTrampoline: rs_join_state_callback_t = { _, result, joinState, ctx in
    completeBox(ctx, result: result.pointee) {
        joinState.map { GameJoinState(cValue: $0.pointee) }
    }
}

private let prepareJoinCallbackTrampoline: rs_prepare_join_callback_t = { _, result, joinResult, ctx in
    completeBox(ctx, result: result.pointee) {
        joinResult.map { PrepareJoinResult(cValue: $0.pointee) }
    }
}

private let achievementsCallbackTrampoline: rs_achievements_callback_t = { _, result, page, ctx in
    completeBox(ctx, result: result.pointee) {
        page.map { AchievementsPage(cValue: $0.pointee) }
    }
}

private let cloudListCallbackTrampoline: rs_cloud_list_callback_t = { _, result, listResult, ctx in
    completeBox(ctx, result: result.pointee) {
        listResult.map { CloudListResult(cValue: $0.pointee) }
    }
}

private let cloudTransferCallbackTrampoline: rs_cloud_transfer_callback_t = { _, result, transferResult, ctx in
    completeBox(ctx, result: result.pointee) {
        transferResult.map { CloudTransferResult(cValue: $0.pointee) }
    }
}

// MARK: - ReadySteamClientSession

/// Actor wrapping a single profile's `rs_session_t`.
///
/// - Retains a strong reference to `runtime` so `rs_runtime_destroy` can never
///   run while this session is alive.
/// - Performs `rs_session_destroy` on a dedicated non-cooperative GCD queue so
///   Swift Concurrency's cooperative thread pool is never blocked.
public actor ReadySteamClientSession {
    private static let lifecycleQueue = DispatchQueue(
        label: "app.ready.ReadySteam.session.lifecycle",
        qos: .userInitiated
    )

    public nonisolated let runtime: ReadySteamRuntime
    public nonisolated let events: AsyncStream<ReadySteamEvent>
    private let lifecycle: SessionLifecycleBox

    public init(
        runtime: ReadySteamRuntime,
        configuration: SessionConfiguration
    ) throws {
        try self.init(runtime: runtime, configuration: configuration, ipcSecret: nil)
    }

    public init(
        runtime: ReadySteamRuntime,
        configuration: SessionConfiguration,
        ipcSecret: Data
    ) throws {
        guard ipcSecret.count == 32 else {
            throw ReadySteamError(code: .invalidArg, detailCode: "ipc_secret_length")
        }
        try self.init(runtime: runtime, configuration: configuration, ipcSecret: Optional(ipcSecret))
    }

    private init(
        runtime: ReadySteamRuntime,
        configuration: SessionConfiguration,
        ipcSecret: Data?
    ) throws {
        let (stream, continuation) = AsyncStream<ReadySteamEvent>.makeStream(
            bufferingPolicy: .bufferingNewest(256)
        )
        let eventBox = EventStreamBox(continuation: continuation)
        let retainedEventBox = Unmanaged.passRetained(eventBox)
        let userDataPtr = retainedEventBox.toOpaque()

        var createdSession: rs_session_t?
        let status: rs_error_t
        do {
            status = try runtime.withHandle { runtimeHandle in
                withOptionalCString(configuration.cacheDirPath) { cacheDirPtr in
                    withOptionalCString(configuration.ipcSocketPath) { ipcSocketPtr in
                        var config = rs_session_config_t(
                            header: makeStructHeader(rs_session_config_t.self),
                            profile_uuid: copyUUIDTuple(configuration.profileUUID),
                            generation_uuid: copyUUIDTuple(configuration.generationUUID),
                            login_id: configuration.loginID,
                            heartbeat_interval_sec: configuration.heartbeatIntervalSec,
                            request_timeout_sec: configuration.requestTimeoutSec,
                            flags: configuration.flags,
                            cache_dir_path: cacheDirPtr,
                            ipc_socket_path: ipcSocketPtr
                        )
                        if let ipcSecret {
                            return ipcSecret.withUnsafeBytes { rawBuf in
                                guard let basePtr = rawBuf.bindMemory(to: UInt8.self).baseAddress else {
                                    return RS_ERR_INVALID_ARG
                                }
                                return rs_session_create_ipc(
                                    runtimeHandle,
                                    &config,
                                    basePtr,
                                    UInt32(ipcSecret.count),
                                    readySteamEventTrampoline,
                                    userDataPtr,
                                    &createdSession
                                )
                            }
                        }
                        return rs_session_create(
                            runtimeHandle,
                            &config,
                            readySteamEventTrampoline,
                            userDataPtr,
                            &createdSession
                        )
                    }
                }
            }
        } catch {
            continuation.finish()
            retainedEventBox.release()
            throw error
        }

        guard status == RS_OK, let validSession = createdSession else {
            continuation.finish()
            retainedEventBox.release()
            throw ReadySteamError(rawError: status != RS_OK ? status : RS_ERR_INTERNAL)
        }

        self.runtime = runtime
        self.events = stream
        self.lifecycle = SessionLifecycleBox(
            session: validSession,
            retainedEventBox: retainedEventBox
        )
    }

    deinit {
        if let (sessionHandle, retainedEventBox) = lifecycle.takeForDestroy() {
            let runtimeRef = runtime
            let lifetime = lifecycle
            Self.lifecycleQueue.async {
                _ = runtimeRef
                lifetime.waitForCallers()
                rs_session_destroy(sessionHandle.raw)
                let box = retainedEventBox.takeRetainedValue()
                box.finish()
            }
        }
    }

    /// Destroys the underlying `rs_session_t` on a dedicated non-cooperative GCD
    /// queue and awaits drain completion without blocking the cooperative pool.
    public func shutdown() async {
        guard let (sessionHandle, retainedEventBox) = lifecycle.takeForDestroy() else { return }
        let runtimeRef = runtime
        let lifetime = lifecycle
        await withCheckedContinuation { (continuation: CheckedContinuation<Void, Never>) in
            Self.lifecycleQueue.async {
                _ = runtimeRef
                lifetime.waitForCallers()
                rs_session_destroy(sessionHandle.raw)
                let box = retainedEventBox.takeRetainedValue()
                box.finish()
                continuation.resume()
            }
        }
    }

    // MARK: - Internal Request Helper

    private func performAsync<Value: Sendable>(
        _ start: (rs_session_t, UnsafeMutablePointer<rs_request_id_t>, UnsafeMutableRawPointer) -> rs_error_t
    ) async throws -> Value {
        try Task.checkCancellation()
        let lifetime = lifecycle
        let holder = RequestBoxHolder<Value>()

        return try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { continuation in
                let box = RequestBox(continuation: continuation)
                holder.set(box)

                let retained = Unmanaged.passRetained(box)
                let ctx = retained.toOpaque()
                var reqID: rs_request_id_t = RS_REQUEST_ID_INVALID
                do {
                    let err = try lifetime.withSession { start($0, &reqID, ctx) }
                    guard err == RS_OK else { throw ReadySteamError(rawError: err) }
                    box.bind(lifecycle: lifetime, requestID: reqID)
                } catch {
                    Unmanaged<RequestBox<Value>>.fromOpaque(ctx).release()
                    box.complete(with: .failure(error))
                }
            }
        } onCancel: {
            holder.cancel()
        }
    }

    // MARK: - Authentication & Connection

    public func beginQRAuth(
        deviceFriendlyName: String? = nil,
        persistentSession: Bool = true,
        onStarted: (@Sendable (UInt64) -> Void)? = nil
    ) async throws -> AccountInfo? {
        try await performAsync { session, reqIDPtr, ctx in
            withOptionalCString(deviceFriendlyName) { namePtr in
                var req = rs_auth_qr_request_t(
                    header: makeStructHeader(rs_auth_qr_request_t.self),
                    device_friendly_name: namePtr,
                    persistent_session: persistentSession,
                    reserved: (0, 0, 0, 0, 0, 0, 0)
                )
                let status = rs_auth_begin_qr(session, &req, reqIDPtr, authCallbackTrampoline, ctx)
                if status == RS_OK { onStarted?(reqIDPtr.pointee) }
                return status
            }
        }
    }

    public func beginCredentialsAuth(
        username: String,
        password: String,
        deviceFriendlyName: String? = nil,
        persistentSession: Bool = true,
        onStarted: (@Sendable (UInt64) -> Void)? = nil
    ) async throws -> AccountInfo? {
        try await performAsync { session, reqIDPtr, ctx in
            username.withCString { userPtr in
                password.withCString { passPtr in
                    withOptionalCString(deviceFriendlyName) { namePtr in
                        var req = rs_auth_credentials_request_t(
                            header: makeStructHeader(rs_auth_credentials_request_t.self),
                            username: userPtr,
                            password: passPtr,
                            device_friendly_name: namePtr,
                            persistent_session: persistentSession,
                            reserved: (0, 0, 0, 0, 0, 0, 0)
                        )
                        let status = rs_auth_begin_credentials(session, &req, reqIDPtr, authCallbackTrampoline, ctx)
                        if status == RS_OK { onStarted?(reqIDPtr.pointee) }
                        return status
                    }
                }
            }
        }
    }

    public func selectGuardMethod(challengeID: String, method: GuardMethod) throws {
        try Task.checkCancellation()
        let status = try lifecycle.withSession { session in
            challengeID.withCString { rs_auth_select_guard_method(session, $0, method.rawValue) }
        }
        guard status == RS_OK else { throw ReadySteamError(rawError: status) }
    }

    public func submitGuardCode(challengeID: String, code: String) async throws {
        let _: Void = try await performAsync { session, reqIDPtr, ctx in
            challengeID.withCString { challengePtr in
                code.withCString { codePtr in
                    var req = rs_auth_guard_request_t(
                        header: makeStructHeader(rs_auth_guard_request_t.self),
                        challenge_id: challengePtr,
                        code: codePtr
                    )
                    return rs_auth_submit_guard_code(session, &req, reqIDPtr, statusCallbackTrampoline, ctx)
                }
            }
        }
    }

    public func connect(
        username: String,
        refreshToken: String,
        loginID: UInt32 = 0,
        flags: UInt32 = 0
    ) async throws -> ConnectResult {
        try await performAsync { session, reqIDPtr, ctx in
            username.withCString { userPtr in
                refreshToken.withCString { tokenPtr in
                    var req = rs_connect_request_t(
                        header: makeStructHeader(rs_connect_request_t.self),
                        username: userPtr,
                        refresh_token: tokenPtr,
                        login_id: loginID,
                        flags: flags
                    )
                    return rs_session_connect(session, &req, reqIDPtr, connectCallbackTrampoline, ctx)
                }
            }
        }
    }

    public func reconnect() async throws -> ConnectResult {
        try await performAsync { session, reqIDPtr, ctx in
            rs_session_reconnect(session, reqIDPtr, connectCallbackTrampoline, ctx)
        }
    }

    public func goOffline() async throws {
        let _: Void = try await performAsync { session, reqIDPtr, ctx in
            rs_session_go_offline(session, reqIDPtr, statusCallbackTrampoline, ctx)
        }
    }

    public func logout(forgetCredentials: Bool = false) async throws {
        let _: Void = try await performAsync { session, reqIDPtr, ctx in
            rs_session_logout(session, forgetCredentials, reqIDPtr, statusCallbackTrampoline, ctx)
        }
    }

    // MARK: - Snapshot

    public func snapshot() throws -> SessionSnapshot {
        var ptr: UnsafeMutablePointer<rs_session_snapshot_t>?
        let err = try lifecycle.withSession { rs_session_get_snapshot($0, &ptr) }
        defer {
            if let ptr {
                rs_session_snapshot_free(ptr)
            }
        }
        guard err == RS_OK, let ptr else {
            throw ReadySteamError(rawError: err != RS_OK ? err : RS_ERR_INTERNAL)
        }
        return SessionSnapshot(cValue: ptr.pointee)
    }

    // MARK: - Library, Catalog, Licensing & Install Planning

    public func fetchLibrary(
        paged: Bool = false,
        includeFreeSub: Bool = true,
        includePlayedFreeGames: Bool = true,
        pageSize: UInt32 = 250,
        language: String? = nil
    ) async throws -> LibrarySnapshot {
        let lifetime = lifecycle
        let holder = PagedLibraryBoxHolder()

        return try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { continuation in
                let box = PagedLibraryRequestBox(continuation: continuation)
                holder.set(box)

                let retained = Unmanaged.passRetained(box)
                let ctx = retained.toOpaque()
                var reqID: rs_request_id_t = RS_REQUEST_ID_INVALID
                do {
                    let err = try lifetime.withSession { session in
                        withOptionalCString(language) { langPtr in
                            var req = rs_library_fetch_request_t(
                                header: makeStructHeader(rs_library_fetch_request_t.self),
                                paged: paged,
                                include_free_sub: includeFreeSub,
                                include_played_free_games: includePlayedFreeGames,
                                reserved: 0,
                                page_size: pageSize,
                                language: langPtr
                            )
                            return rs_library_fetch(session, &req, &reqID, pagedLibraryCallbackTrampoline, ctx)
                        }
                    }
                    guard err == RS_OK else { throw ReadySteamError(rawError: err) }
                    box.bind(lifecycle: lifetime, requestID: reqID)
                } catch {
                    let failure = error as? ReadySteamError ?? ReadySteamError(rawError: RS_ERR_INTERNAL)
                    if box.failSynchronously(failure) {
                        Unmanaged<PagedLibraryRequestBox>.fromOpaque(ctx).release()
                    }
                }
            }
        } onCancel: {
            holder.cancel()
        }
    }

    public nonisolated func libraryPages(
        includeFreeSub: Bool = true,
        includePlayedFreeGames: Bool = true,
        pageSize: UInt32 = 250,
        language: String? = nil
    ) -> AsyncThrowingStream<LibrarySnapshot, Error> {
        AsyncThrowingStream { continuation in
            let box = LibraryPageStreamBox(continuation: continuation)
            continuation.onTermination = { _ in
                box.cancel()
            }

            let retained = Unmanaged.passRetained(box)
            let ctx = retained.toOpaque()
            var reqID: rs_request_id_t = RS_REQUEST_ID_INVALID
            do {
                let err = try lifecycle.withSession { session in
                    withOptionalCString(language) { langPtr in
                        var req = rs_library_fetch_request_t(
                            header: makeStructHeader(rs_library_fetch_request_t.self),
                            paged: true,
                            include_free_sub: includeFreeSub,
                            include_played_free_games: includePlayedFreeGames,
                            reserved: 0,
                            page_size: pageSize,
                            language: langPtr
                        )
                        return rs_library_fetch(session, &req, &reqID, streamLibraryCallbackTrampoline, ctx)
                    }
                }
                guard err == RS_OK else { throw ReadySteamError(rawError: err) }
                box.bind(lifecycle: lifecycle, requestID: reqID)
            } catch {
                let failure = error as? ReadySteamError ?? ReadySteamError(rawError: RS_ERR_INTERNAL)
                if box.failSynchronously(failure) {
                    Unmanaged<LibraryPageStreamBox>.fromOpaque(ctx).release()
                }
            }
        }
    }

    public func fetchCatalogDetails(
        appID: UInt32,
        bypassCache: Bool = false,
        language: String? = nil
    ) async throws -> CatalogDetails {
        try await performAsync { session, reqIDPtr, ctx in
            withOptionalCString(language) { langPtr in
                var req = rs_catalog_details_request_t(
                    header: makeStructHeader(rs_catalog_details_request_t.self),
                    app_id: appID,
                    bypass_cache: bypassCache,
                    reserved: (0, 0, 0),
                    language: langPtr
                )
                return rs_catalog_fetch_details(session, &req, reqIDPtr, catalogCallbackTrampoline, ctx)
            }
        }
    }

    public func authorizeGame(appID: UInt32, flags: UInt32 = 0) async throws -> GameAuthResult {
        try await performAsync { session, reqIDPtr, ctx in
            var req = rs_game_auth_request_t(
                header: makeStructHeader(rs_game_auth_request_t.self),
                app_id: appID,
                flags: flags
            )
            return rs_licensing_authorize_game(session, &req, reqIDPtr, gameAuthCallbackTrampoline, ctx)
        }
    }

    public func getInstallSizeOverview(_ request: InstallPlanRequest) async throws -> InstallPlan {
        try await performAsync { session, reqIDPtr, ctx in
            withOptionalCString(request.branch) { branchPtr in
                withOptionalCString(request.language) { langPtr in
                    withOptionalCString(request.architecture) { archPtr in
                        var req = rs_install_plan_request_t(
                            header: makeStructHeader(rs_install_plan_request_t.self),
                            app_id: request.appID,
                            platform: request.platform.rawValue,
                            branch: branchPtr,
                            language: langPtr,
                            architecture: archPtr
                        )
                        return rs_content_get_install_size_overview(session, &req, reqIDPtr, installPlanCallbackTrampoline, ctx)
                    }
                }
            }
        }
    }

    public func buildInstallPlan(
        _ request: InstallPlanRequest,
        verifyDepotKeys: Bool = true
    ) async throws -> InstallPlan {
        try await performAsync { session, reqIDPtr, ctx in
            withOptionalCString(request.branch) { branchPtr in
                withOptionalCString(request.language) { langPtr in
                    withOptionalCString(request.architecture) { archPtr in
                        var req = rs_install_plan_request_t(
                            header: makeStructHeader(rs_install_plan_request_t.self),
                            app_id: request.appID,
                            platform: request.platform.rawValue,
                            branch: branchPtr,
                            language: langPtr,
                            architecture: archPtr
                        )
                        return rs_content_build_install_plan(session, &req, verifyDepotKeys, reqIDPtr, installPlanCallbackTrampoline, ctx)
                    }
                }
            }
        }
    }

    // MARK: - Social & Achievements

    public func fetchFriends(offset: UInt32 = 0, limit: UInt32 = 0) async throws -> FriendsSnapshot {
        try await performAsync { session, reqIDPtr, ctx in
            var req = rs_friends_fetch_request_t(
                header: makeStructHeader(rs_friends_fetch_request_t.self),
                offset: offset,
                limit: limit
            )
            return rs_friends_fetch(session, &req, reqIDPtr, friendsCallbackTrampoline, ctx)
        }
    }

    public func setPresence(_ personaState: PersonaState) async throws {
        let _: Void = try await performAsync { session, reqIDPtr, ctx in
            rs_social_set_presence(session, personaState.rawValue, reqIDPtr, statusCallbackTrampoline, ctx)
        }
    }

    public func setPersonaName(_ displayName: String) async throws -> SocialMutationResult {
        try await performAsync { session, reqIDPtr, ctx in
            displayName.withCString { namePtr in
                rs_social_set_persona_name(session, namePtr, reqIDPtr, socialMutationCallbackTrampoline, ctx)
            }
        }
    }

    public func friendAction(
        _ action: FriendAction,
        targetSteamID: UInt64
    ) async throws -> SocialMutationResult {
        try await performAsync { session, reqIDPtr, ctx in
            rs_social_friend_action(session, action.rawValue, targetSteamID, reqIDPtr, socialMutationCallbackTrampoline, ctx)
        }
    }

    public func getPrivacy() async throws -> PrivacySettings {
        try await performAsync { session, reqIDPtr, ctx in
            rs_social_get_privacy(session, reqIDPtr, privacyCallbackTrampoline, ctx)
        }
    }

    public func getPresence() async throws -> PresenceDetails {
        try await performAsync { session, reqIDPtr, ctx in
            rs_social_get_presence(session, reqIDPtr, presenceDetailsCallbackTrampoline, ctx)
        }
    }

    public func chatHistory(peerSteamID: UInt64) async throws -> ChatHistory {
        try await performAsync { session, reqIDPtr, ctx in
            rs_social_chat_history(session, peerSteamID, reqIDPtr, chatHistoryCallbackTrampoline, ctx)
        }
    }

    public func chatSend(
        peerSteamID: UInt64,
        messageUUID: String = UUID().uuidString,
        text: String
    ) async throws -> ChatSendResult {
        try await performAsync { session, reqIDPtr, ctx in
            messageUUID.withCString { uuidPtr in
                text.withCString { textPtr in
                    var req = rs_chat_send_request_t(
                        header: makeStructHeader(rs_chat_send_request_t.self),
                        peer_steam_id: peerSteamID,
                        message_uuid: uuidPtr,
                        text: textPtr
                    )
                    return rs_social_chat_send(session, &req, reqIDPtr, chatSendCallbackTrampoline, ctx)
                }
            }
        }
    }

    public func requestRichPresence(peerSteamID: UInt64) async throws {
        let _: Void = try await performAsync { session, reqIDPtr, ctx in
            rs_social_request_rich_presence(session, peerSteamID, reqIDPtr, statusCallbackTrampoline, ctx)
        }
    }

    public func getGameJoinState(appID: UInt32) async throws -> GameJoinState {
        try await performAsync { session, reqIDPtr, ctx in
            rs_social_get_game_join_state(session, appID, reqIDPtr, joinStateCallbackTrampoline, ctx)
        }
    }

    public func inviteToGame(peerSteamID: UInt64, appID: UInt32) async throws {
        let _: Void = try await performAsync { session, reqIDPtr, ctx in
            rs_social_invite_to_game(session, peerSteamID, appID, reqIDPtr, statusCallbackTrampoline, ctx)
        }
    }

    public func prepareJoin(inviteID: String) async throws -> PrepareJoinResult {
        try await performAsync { session, reqIDPtr, ctx in
            inviteID.withCString { idPtr in
                rs_social_prepare_join(session, idPtr, reqIDPtr, prepareJoinCallbackTrampoline, ctx)
            }
        }
    }

    public func dismissInvite(inviteID: String) async throws {
        let _: Void = try await performAsync { session, reqIDPtr, ctx in
            inviteID.withCString { idPtr in
                rs_social_dismiss_invite(session, idPtr, reqIDPtr, statusCallbackTrampoline, ctx)
            }
        }
    }

    public func fetchAchievements(
        appID: UInt32,
        offset: UInt32 = 0,
        limit: UInt32 = 200,
        refresh: Bool = false,
        language: String? = nil
    ) async throws -> AchievementsPage {
        try await performAsync { session, reqIDPtr, ctx in
            withOptionalCString(language) { langPtr in
                var req = rs_achievements_request_t(
                    header: makeStructHeader(rs_achievements_request_t.self),
                    app_id: appID,
                    offset: offset,
                    limit: limit,
                    refresh: refresh,
                    reserved: (0, 0, 0),
                    language: langPtr
                )
                return rs_achievements_fetch(session, &req, reqIDPtr, achievementsCallbackTrampoline, ctx)
            }
        }
    }

    // MARK: - Steam Cloud

    public func cloudList(appID: UInt32, offset: UInt32 = 0, expectedAccount: UInt64 = 0) async throws -> CloudListResult {
        try await performAsync { session, reqIDPtr, ctx in
            var req = rs_cloud_list_request_t(
                header: makeStructHeader(rs_cloud_list_request_t.self),
                app_id: appID,
                offset: offset,
                expected_account: expectedAccount
            )
            return rs_cloud_list(session, &req, reqIDPtr, cloudListCallbackTrampoline, ctx)
        }
    }

    public func cloudDownload(
        appID: UInt32,
        offset: UInt32 = 0,
        name: String,
        expectedSHA1Hex: String,
        destinationPath: String,
        expectedAccount: UInt64 = 0
    ) async throws -> CloudTransferResult {
        try await performAsync { session, reqIDPtr, ctx in
            name.withCString { namePtr in
                expectedSHA1Hex.withCString { shaPtr in
                    destinationPath.withCString { destPtr in
                        var req = rs_cloud_download_request_t(
                            header: makeStructHeader(rs_cloud_download_request_t.self),
                            app_id: appID,
                            offset: offset,
                            name: namePtr,
                            expected_sha1_hex: shaPtr,
                            destination_path: destPtr,
                            expected_account: expectedAccount
                        )
                        return rs_cloud_download(session, &req, reqIDPtr, cloudTransferCallbackTrampoline, ctx)
                    }
                }
            }
        }
    }

    public func cloudUpload(
        appID: UInt32,
        offset: UInt32 = 0,
        name: String,
        expectedRemoteSHA1Hex: String,
        sourcePath: String,
        backupPath: String,
        expectedAccount: UInt64 = 0
    ) async throws -> CloudTransferResult {
        try await performAsync { session, reqIDPtr, ctx in
            name.withCString { namePtr in
                expectedRemoteSHA1Hex.withCString { shaPtr in
                    sourcePath.withCString { srcPtr in
                        backupPath.withCString { backupPtr in
                            var req = rs_cloud_upload_request_t(
                                header: makeStructHeader(rs_cloud_upload_request_t.self),
                                app_id: appID,
                                offset: offset,
                                name: namePtr,
                                expected_remote_sha1_hex: shaPtr,
                                source_path: srcPtr,
                                backup_path: backupPtr,
                                expected_account: expectedAccount
                            )
                            return rs_cloud_upload(session, &req, reqIDPtr, cloudTransferCallbackTrampoline, ctx)
                        }
                    }
                }
            }
        }
    }
}

// MARK: - Cancellation Holders

private final class RequestBoxHolder<Value: Sendable>: @unchecked Sendable {
    private let lock = NSLock()
    private var box: RequestBox<Value>?
    private var cancelled = false

    func set(_ box: RequestBox<Value>) {
        var shouldCancel = false
        lock.lock()
        self.box = box
        shouldCancel = cancelled
        lock.unlock()

        if shouldCancel {
            box.cancel()
        }
    }

    func cancel() {
        let currentBox: RequestBox<Value>?
        lock.lock()
        cancelled = true
        currentBox = box
        lock.unlock()

        currentBox?.cancel()
    }
}

private final class PagedLibraryBoxHolder: @unchecked Sendable {
    private let lock = NSLock()
    private var box: PagedLibraryRequestBox?
    private var cancelled = false

    func set(_ box: PagedLibraryRequestBox) {
        var shouldCancel = false
        lock.lock()
        self.box = box
        shouldCancel = cancelled
        lock.unlock()

        if shouldCancel {
            box.cancel()
        }
    }

    func cancel() {
        let currentBox: PagedLibraryRequestBox?
        lock.lock()
        cancelled = true
        currentBox = box
        lock.unlock()

        currentBox?.cancel()
    }
}

private final class ContentProgressBox: Sendable {
    let report: @Sendable (SteamContentProgress) -> Void

    init(_ report: @escaping @Sendable (SteamContentProgress) -> Void) {
        self.report = report
    }
}

private let contentProgressTrampoline: rs_content_install_progress_callback_t = { _, value, context in
    guard let context else { return }
    let report = Unmanaged<ContentProgressBox>.fromOpaque(context).takeUnretainedValue().report
    let event = value.pointee
    report(SteamContentProgress(phase: String(cString: event.phase),
        bytesCompleted: event.bytes_completed, bytesTotal: event.bytes_total,
        networkBytesReceived: event.network_bytes_received))
}

private let contentCompletionTrampoline: rs_content_install_callback_t = { _, result, bytes, size, context in
    completeBox(context, result: result.pointee) {
        bytes.map { SteamContentResult(data: Data(bytes: $0, count: size)) }
    }
}

extension ReadySteamClientSession {
    public func contentInstall(
        _ request: SteamContentRequest, progress: (@Sendable (SteamContentProgress) -> Void)? = nil
    ) async throws -> SteamContentResult {
        let progressBox = progress.map(ContentProgressBox.init)
        // The worker emits progress before its terminal callback, including on
        // cancellation. Keep this independent callback context alive until then.
        defer { withExtendedLifetime(progressBox) {} }
        return try await performAsync { session, requestID, context in
            request.expectedPlanFingerprint.withCString { fingerprint in
                request.target.path.withCString { target in
                    request.stateRoot.path.withCString { root in
                        request.jobID.uuidString.lowercased().withCString { job in
                            withOptionalCString(request.plan.branch) { branch in
                                withOptionalCString(request.plan.language) { language in
                                    withOptionalCString(request.plan.architecture) { architecture in
                                        withOptionalCString(request.variantID) { variant in
                                            withOptionalCString(request.targetIdentity?.volumeUUID) { volume in
                                                withOptionalCString(request.previousPlanFingerprint) { previous in
                                                    var input = rs_content_install_request_t(
                                                        header: makeStructHeader(rs_content_install_request_t.self),
                                                        app_id: request.plan.appID,
                                                        platform: request.plan.platform.rawValue,
                                                        mode: request.mode.rawValue,
                                                        steam_id: request.steamID,
                                                        reserved_bytes: request.reservedBytes ?? 0,
                                                        target_device: request.targetIdentity?.device ?? 0,
                                                        target_inode: request.targetIdentity?.inode ?? 0,
                                                        target_volume_uuid: volume, branch: branch, language: language,
                                                        architecture: architecture, plan_fingerprint_sha256: fingerprint,
                                                        previous_plan_fingerprint_sha256: previous,
                                                        target_directory: target, state_root: root, job_uuid: job,
                                                        variant_id: variant)
                                                    let progressContext = progressBox.map { Unmanaged.passUnretained($0).toOpaque() }
                                                    return rs_content_install(session, &input, requestID,
                                                        progressBox == nil ? nil : contentProgressTrampoline, progressContext,
                                                        contentCompletionTrampoline, context)
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
