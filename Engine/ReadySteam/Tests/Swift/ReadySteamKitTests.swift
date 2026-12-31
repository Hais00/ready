// SPDX-License-Identifier: GPL-3.0-only

import Foundation
import XCTest
@testable import ReadySteamKit
import ReadySteam

@_silgen_name("rs_cshim_runtime_config_init")
private func rs_cshim_runtime_config_init(_ config: UnsafeMutablePointer<rs_runtime_config_t>)

@_silgen_name("rs_cshim_session_config_init")
private func rs_cshim_session_config_init(_ config: UnsafeMutablePointer<rs_session_config_t>)

@_silgen_name("rs_cshim_validate_struct_header")
private func rs_cshim_validate_struct_header(
    _ header: UnsafePointer<rs_struct_header_t>,
    _ minRequiredSize: UInt32
) -> rs_error_t

final class ReadySteamKitTests: XCTestCase {

    // MARK: - C ABI Header & Shim Interop

    func testCShimConfigInitAndStructHeaderValidation() {
        var runtimeConfig = rs_runtime_config_t()
        rs_cshim_runtime_config_init(&runtimeConfig)
        XCTAssertEqual(runtimeConfig.header.struct_size, UInt32(MemoryLayout<rs_runtime_config_t>.stride))
        XCTAssertEqual(runtimeConfig.transport_mode, RS_TRANSPORT_DIRECT)
        XCTAssertEqual(runtimeConfig.log_level, RS_LOG_WARN)

        let swiftRuntimeHeader = makeStructHeader(rs_runtime_config_t.self)
        XCTAssertEqual(swiftRuntimeHeader.struct_size, runtimeConfig.header.struct_size)
        XCTAssertEqual(swiftRuntimeHeader.abi_version, runtimeConfig.header.abi_version)
        XCTAssertEqual(
            withUnsafePointer(to: swiftRuntimeHeader) {
                rs_cshim_validate_struct_header($0, UInt32(MemoryLayout<rs_runtime_config_t>.stride))
            },
            RS_OK
        )

        var sessionConfig = rs_session_config_t()
        rs_cshim_session_config_init(&sessionConfig)
        XCTAssertEqual(sessionConfig.header.struct_size, UInt32(MemoryLayout<rs_session_config_t>.stride))
        XCTAssertEqual(sessionConfig.heartbeat_interval_sec, 15)

        let swiftSessionHeader = makeStructHeader(rs_session_config_t.self)
        XCTAssertEqual(swiftSessionHeader.struct_size, sessionConfig.header.struct_size)
        XCTAssertEqual(swiftSessionHeader.abi_version, sessionConfig.header.abi_version)
        XCTAssertEqual(
            withUnsafePointer(to: swiftSessionHeader) {
                rs_cshim_validate_struct_header($0, UInt32(MemoryLayout<rs_session_config_t>.stride))
            },
            RS_OK
        )

        var badHeader = swiftSessionHeader
        badHeader.struct_size = 4
        XCTAssertEqual(
            withUnsafePointer(to: badHeader) {
                rs_cshim_validate_struct_header($0, UInt32(MemoryLayout<rs_session_config_t>.stride))
            },
            RS_ERR_ABI_MISMATCH
        )
    }

    // MARK: - Error Mapping & Fixed String Decoding

    func testErrorMappingAndResultInfo() {
        let codes: [(rs_error_t, ReadySteamErrorCode)] = [
            (RS_ERR_INVALID_ARG, .invalidArg),
            (RS_ERR_ABI_MISMATCH, .abiMismatch),
            (RS_ERR_NOT_INITIALIZED, .notInitialized),
            (RS_ERR_BUSY, .busy),
            (RS_ERR_CANCELLED, .cancelled),
            (RS_ERR_TIMEOUT, .timeout),
            (RS_ERR_NETWORK, .network),
            (RS_ERR_DISCONNECTED, .disconnected),
            (RS_ERR_NOT_ONLINE, .notOnline),
            (RS_ERR_RATE_LIMITED, .rateLimited),
            (RS_ERR_AUTH_REQUIRED, .authRequired),
            (RS_ERR_AUTH_FAILED, .authFailed),
            (RS_ERR_INVALID_GUARD_CODE, .invalidGuardCode),
            (RS_ERR_CREDENTIALS_REJECTED, .credentialsRejected),
            (RS_ERR_REMOTE_KICK, .remoteKick),
            (RS_ERR_NOT_AUTHORIZED, .notAuthorized),
            (RS_ERR_ACCOUNT_MISMATCH, .accountMismatch),
            (RS_ERR_PROFILE_ISOLATION, .profileIsolation),
            (RS_ERR_PROTOCOL, .protocolError),
            (RS_ERR_CLOUD_CONFLICT, .cloudConflict),
            (RS_ERR_CLOUD_VERSION_CHANGED, .cloudVersionChanged),
            (RS_ERR_CLOUD_INTEGRITY, .cloudIntegrity),
            (RS_ERR_CLOUD_TOO_LARGE, .cloudTooLarge),
            (RS_ERR_IO, .io),
            (RS_ERR_INTERNAL, .internalError),
            (RS_ERR_NOT_IMPLEMENTED, .notImplemented),
            (RS_ERR_NOT_FOUND, .notFound),
            (RS_ERR_ALREADY_EXISTS, .alreadyExists),
            (RS_ERR_NOT_A_FRIEND, .notAFriend),
            (RS_ERR_REQUEST_NO_LONGER_PENDING, .requestNoLongerPending),
            (RS_ERR_INVITE_EXPIRED, .inviteExpired),
            (RS_ERR_GAME_JOIN_NOT_PUBLISHED, .gameJoinNotPublished),
            (RS_ERR_ACHIEVEMENT_SCHEMA_CHANGED, .achievementSchemaChanged),
            (RS_ERR_CHAT_SEND_REJECTED, .chatSendRejected),
        ]
        for (raw, expected) in codes {
            XCTAssertEqual(ReadySteamErrorCode(rawValue: raw), expected)
            XCTAssertEqual(expected.rawValue, raw)
        }

        XCTAssertEqual(ReadySteamErrorCode(rawValue: -9999), .unknown(-9999))
        XCTAssertEqual(ReadySteamFailureReason(rawValue: 99), .unknown(99))

        var info = rs_result_info_t()
        info.error = RS_ERR_RATE_LIMITED
        info.steam_eresult = 84
        info.reason_enum = RS_FAIL_REASON_UM_RESULT
        info.retry_after_sec = 45
        writeCString("rate_limit_exceeded", into: &info.detail_code)

        let mapped = ReadySteamError(resultInfo: info)
        XCTAssertEqual(mapped.code, .rateLimited)
        XCTAssertEqual(mapped.steamEResult, 84)
        XCTAssertEqual(mapped.failureReason, .umResult)
        XCTAssertEqual(mapped.retryAfterSec, 45)
        XCTAssertEqual(mapped.detailCode, "rate_limit_exceeded")
        XCTAssertTrue(mapped.localizedDescription.contains("rate_limit_exceeded"))
    }

    func testFixedCStringHandlesUnterminatedBuffers() {
        var buf: (UInt8, UInt8, UInt8, UInt8) = (0x41, 0x42, 0x43, 0x44)
        XCTAssertEqual(decodeFixedCString(buf), "ABCD")
        buf.2 = 0
        XCTAssertEqual(decodeFixedCString(buf), "AB")
    }

    // MARK: - Event Decoding (All 12 RS_EVENT_* Kinds)

    func testAllTwelveEventsDecodeAndRedactSecrets() {
        var stateEvent = makeEvent(kind: RS_EVENT_STATE, sequence: 1, epoch: 10)
        stateEvent.data.state.state = RS_CONN_ONLINE
        stateEvent.data.state.result_context = RS_CONN_CTX_LOGON_RESPONSE
        stateEvent.data.state.steam_eresult = 1
        stateEvent.data.state.invalidate_credentials = false
        stateEvent.data.state.retry_after_sec = 2.5
        writeCString("connected", into: &stateEvent.data.state.reason)
        let decodedState = ReadySteamEvent(cEvent: stateEvent)
        XCTAssertEqual(decodedState?.sequence, 1)
        XCTAssertEqual(decodedState?.sessionEpoch, 10)
        if case .stateChanged(let payload)? = decodedState {
            XCTAssertEqual(payload.state, .online)
            XCTAssertEqual(payload.resultContext, .logonResponse)
            XCTAssertEqual(payload.steamEResult, 1)
            XCTAssertEqual(payload.retryAfterSec, 2.5)
            XCTAssertEqual(payload.reason, "connected")
        } else {
            XCTFail("Expected stateChanged")
        }

        "https://s.team/q/abc".withCString { urlPtr in
            var qrEvent = makeEvent(kind: RS_EVENT_QR_CHALLENGE, sequence: 2, epoch: 10)
            qrEvent.data.qr_challenge = rs_qr_challenge_event_t(request_id: 99, url: urlPtr)
            if case .qrChallenge(let payload)? = ReadySteamEvent(cEvent: qrEvent) {
                XCTAssertEqual(payload.requestID, 99)
                XCTAssertEqual(payload.url, "https://s.team/q/abc")
            } else {
                XCTFail("Expected qrChallenge")
            }
        }

        var guardEvent = makeEvent(kind: RS_EVENT_GUARD_CHALLENGE, sequence: 3, epoch: 10)
        guardEvent.data.guard_challenge.request_id = 100
        guardEvent.data.guard_challenge.method = RS_GUARD_EMAIL_CODE
        guardEvent.data.guard_challenge.previous_incorrect = true
        writeCString("chal-1", into: &guardEvent.data.guard_challenge.challenge_id)
        writeCString("Check email", into: &guardEvent.data.guard_challenge.instructions)
        if case .guardChallenge(let payload)? = ReadySteamEvent(cEvent: guardEvent) {
            XCTAssertEqual(payload.method, .emailCode)
            XCTAssertTrue(payload.previousIncorrect)
            XCTAssertEqual(payload.challengeID, "chal-1")
            XCTAssertEqual(payload.instructions, "Check email")
        } else {
            XCTFail("Expected guardChallenge")
        }

        "alice".withCString { userPtr in
            "secret-refresh-token-value".withCString { tokenPtr in
                var credEvent = makeEvent(kind: RS_EVENT_CREDENTIALS, sequence: 4, epoch: 10)
                credEvent.data.credentials = rs_credentials_event_t(
                    request_id: 101,
                    username: userPtr,
                    refresh_token: tokenPtr
                )
                if case .credentialsMinted(let payload)? = ReadySteamEvent(cEvent: credEvent) {
                    XCTAssertEqual(payload.username, "alice")
                    XCTAssertEqual(payload.refreshToken, "secret-refresh-token-value")
                    XCTAssertFalse(payload.description.contains("secret-refresh-token-value"))
                    XCTAssertTrue(payload.description.contains("<redacted>"))
                } else {
                    XCTFail("Expected credentialsMinted")
                }
            }
        }

        var personaEvent = makeEvent(kind: RS_EVENT_PERSONA, sequence: 5, epoch: 10)
        personaEvent.data.persona.account.steam_id = 76561198000000001
        personaEvent.data.persona.account.persona_state = RS_PERSONA_BUSY
        writeCString("alice", into: &personaEvent.data.persona.account.account_name)
        writeCString("Alice", into: &personaEvent.data.persona.account.display_name)
        if case .personaUpdated(let payload)? = ReadySteamEvent(cEvent: personaEvent) {
            XCTAssertEqual(payload.account.steamID, 76561198000000001)
            XCTAssertEqual(payload.account.personaState, .busy)
            XCTAssertEqual(payload.account.displayName, "Alice")
        } else {
            XCTFail("Expected personaUpdated")
        }

        var cFriend = rs_friend_info_t()
        cFriend.steam_id = 76561198000000002
        cFriend.persona_state = RS_PERSONA_ONLINE
        cFriend.relationship = RS_FRIEND_REL_FRIEND
        cFriend.game_app_id = 440
        writeCString("Bob", into: &cFriend.display_name)
        writeCString("Team Fortress 2", into: &cFriend.game_name)
        withUnsafeMutablePointer(to: &cFriend) { friendPtr in
            var friendsEvent = makeEvent(kind: RS_EVENT_FRIENDS, sequence: 6, epoch: 10)
            friendsEvent.data.friends = rs_friends_event_t(
                changed: true,
                incremental: true,
                reserved: (0, 0),
                count: 1,
                friends: friendPtr
            )
            if case .friendsUpdated(let payload)? = ReadySteamEvent(cEvent: friendsEvent) {
                XCTAssertTrue(payload.changed)
                XCTAssertTrue(payload.incremental)
                XCTAssertEqual(payload.friends.count, 1)
                XCTAssertEqual(payload.friends.first?.displayName, "Bob")
                XCTAssertEqual(payload.friends.first?.gameAppID, 440)
            } else {
                XCTFail("Expected friendsUpdated")
            }
        }

        var playingEvent = makeEvent(kind: RS_EVENT_PLAYING_SESSION, sequence: 7, epoch: 10)
        playingEvent.data.playing_session.playing_session = rs_playing_session_t(
            playing_blocked: true,
            reserved: (0, 0, 0),
            playing_app_id: 730
        )
        if case .playingSessionChanged(let payload)? = ReadySteamEvent(cEvent: playingEvent) {
            XCTAssertTrue(payload.playingSession.playingBlocked)
            XCTAssertEqual(payload.playingSession.playingAppID, 730)
        } else {
            XCTFail("Expected playingSessionChanged")
        }

        "Hello!".withCString { textPtr in
            var chatEvent = makeEvent(kind: RS_EVENT_CHAT_MESSAGE, sequence: 8, epoch: 10)
            chatEvent.data.chat_message.message.friend_steam_id = 76561198000000002
            chatEvent.data.chat_message.message.sender_steam_id = 76561198000000002
            chatEvent.data.chat_message.message.timestamp_unix = 1700000000
            chatEvent.data.chat_message.message.ordinal = 1
            chatEvent.data.chat_message.message.state = RS_CHAT_STATE_SERVER_CONFIRMED
            chatEvent.data.chat_message.message.outgoing = false
            writeCString("msg-1", into: &chatEvent.data.chat_message.message.message_id)
            chatEvent.data.chat_message.message.text = textPtr
            if case .chatMessage(let payload)? = ReadySteamEvent(cEvent: chatEvent) {
                XCTAssertEqual(payload.message.text, "Hello!")
                XCTAssertEqual(payload.message.state, .serverConfirmed)
            } else {
                XCTFail("Expected chatMessage")
            }
        }

        var typingEvent = makeEvent(kind: RS_EVENT_CHAT_TYPING, sequence: 9, epoch: 10)
        typingEvent.data.chat_typing.friend_steam_id = 76561198000000002
        if case .chatTyping(let payload)? = ReadySteamEvent(cEvent: typingEvent) {
            XCTAssertEqual(payload.friendSteamID, 76561198000000002)
        } else {
            XCTFail("Expected chatTyping")
        }

        var inviteEvent = makeEvent(kind: RS_EVENT_GAME_INVITE, sequence: 10, epoch: 10)
        inviteEvent.data.game_invite.invite.friend_steam_id = 76561198000000002
        inviteEvent.data.game_invite.invite.app_id = 730
        inviteEvent.data.game_invite.invite.kind = RS_INVITE_KIND_GAME
        writeCString("inv-1", into: &inviteEvent.data.game_invite.invite.invite_id)
        writeCString("+connect 127.0.0.1:27015", into: &inviteEvent.data.game_invite.invite.connect_string)
        if case .gameInvite(let payload)? = ReadySteamEvent(cEvent: inviteEvent) {
            XCTAssertEqual(payload.invite.inviteID, "inv-1")
            XCTAssertEqual(payload.invite.connectString, "+connect 127.0.0.1:27015")
        } else {
            XCTFail("Expected gameInvite")
        }

        "connect".withCString { keyPtr in
            "+connect 127.0.0.1:27015".withCString { valPtr in
                var kv = rs_rich_presence_kv_t(key: keyPtr, value: valPtr)
                withUnsafePointer(to: &kv) { kvPtr in
                    var rpEvent = makeEvent(kind: RS_EVENT_RICH_PRESENCE, sequence: 11, epoch: 10)
                    rpEvent.data.rich_presence.entry = rs_rich_presence_entry_t(
                        friend_steam_id: 76561198000000002,
                        app_id: 730,
                        kv_count: 1,
                        kvs: kvPtr
                    )
                    if case .richPresenceUpdated(let payload)? = ReadySteamEvent(cEvent: rpEvent) {
                        XCTAssertEqual(payload.entry.values["connect"], "+connect 127.0.0.1:27015")
                    } else {
                        XCTFail("Expected richPresenceUpdated")
                    }
                }
            }
        }

        var hbEvent = makeEvent(kind: RS_EVENT_HEARTBEAT, sequence: 12, epoch: 10)
        hbEvent.data.heartbeat = rs_heartbeat_event_t(
            state: RS_CONN_ONLINE,
            reserved: 0,
            sequence: 12,
            session_epoch: 10
        )
        if case .heartbeat(let payload)? = ReadySteamEvent(cEvent: hbEvent) {
            XCTAssertEqual(payload.state, .online)
            XCTAssertEqual(payload.sequence, 12)
        } else {
            XCTFail("Expected heartbeat")
        }

        XCTAssertNil(ReadySteamEvent(cEvent: makeEvent(kind: 999, sequence: 13, epoch: 10)))
    }

    // MARK: - Model Marshaling

    func testAllModelConversions() {
        var cPlan = rs_install_plan_t()
        cPlan.header = makeStructHeader(rs_install_plan_t.self)
        cPlan.app_id = 440
        cPlan.platform = RS_PLATFORM_WINDOWS
        writeCString("public", into: &cPlan.branch)
        writeCString("english", into: &cPlan.language)
        writeCString("64", into: &cPlan.architecture)
        cPlan.download_bytes = 1024
        cPlan.installed_bytes = 2048
        cPlan.required_bytes = 4096
        cPlan.has_download_bytes = true
        cPlan.has_installed_bytes = true
        cPlan.has_required_bytes = true
        cPlan.verified = true
        cPlan.available = true
        cPlan.launch_metadata_available = true
        writeCString("ready", into: &cPlan.status)

        let plan = InstallPlan(cValue: cPlan)
        XCTAssertEqual(plan.appID, 440)
        XCTAssertEqual(plan.platform, .windows)
        XCTAssertEqual(plan.branch, "public")
        XCTAssertEqual(plan.downloadBytes, 1024)
        XCTAssertEqual(plan.installedBytes, 2048)
        XCTAssertEqual(plan.requiredBytes, 4096)
        XCTAssertTrue(plan.verified)

        XCTAssertEqual(PlatformMask.windows.rawValue, 2)
        XCTAssertEqual(PlatformMask.macos.rawValue, 4)
        XCTAssertEqual(PlatformMask.linux.rawValue, 8)

        var cSnapshot = rs_session_snapshot_t()
        cSnapshot.header = makeStructHeader(rs_session_snapshot_t.self)
        cSnapshot.connection_state = RS_CONN_ONLINE
        cSnapshot.result_context = RS_CONN_CTX_LOGON_RESPONSE
        cSnapshot.session_epoch = 7
        cSnapshot.backend_session_ready = true
        cSnapshot.has_account = true
        cSnapshot.account.steam_id = 42
        writeCString("ready", into: &cSnapshot.reason)
        let snapshot = SessionSnapshot(cValue: cSnapshot)
        XCTAssertEqual(snapshot.connectionState, .online)
        XCTAssertEqual(snapshot.sessionEpoch, 7)
        XCTAssertEqual(snapshot.account?.steamID, 42)
        XCTAssertNil(snapshot.playingSession)

        var cPrivacy = rs_privacy_settings_t()
        cPrivacy.profile_privacy = RS_PRIVACY_FRIENDS_ONLY
        cPrivacy.profile_privacy_known = true
        let privacy = PrivacySettings(cValue: cPrivacy)
        XCTAssertEqual(privacy.profilePrivacy, .friendsOnly)
        XCTAssertTrue(privacy.profilePrivacyKnown)

        var cCloudList = rs_cloud_list_result_t()
        cCloudList.app_id = 440
        cCloudList.has_more = true
        cCloudList.next_offset = 50
        "save.dat".withCString { namePtr in
            var file = rs_cloud_file_info_t(
                size_bytes: 128,
                reserved: 0,
                modified_unix: 1700000000,
                name: namePtr,
                sha1_hex: (0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0),
                reserved_pad: (0, 0, 0, 0, 0, 0, 0)
            )
            writeCString("da39a3ee5e6b4b0d3255bfef95601890afd80709", into: &file.sha1_hex)
            withUnsafeMutablePointer(to: &file) { filePtr in
                cCloudList.count = 1
                cCloudList.files = filePtr
                let list = CloudListResult(cValue: cCloudList)
                XCTAssertEqual(list.files.count, 1)
                XCTAssertEqual(list.files.first?.name, "save.dat")
                XCTAssertEqual(list.files.first?.sha1Hex, "da39a3ee5e6b4b0d3255bfef95601890afd80709")
            }
        }
    }

    // MARK: - Runtime & Session Offline Lifecycle, Error Mapping & Cancellation

    func testRuntimeAndSessionLifecycleAndCancellation() async throws {
        let profileUUID = UUID()
        let generationUUID = UUID()
        var runtime: ReadySteamRuntime? = try ReadySteamRuntime(
            configuration: RuntimeConfiguration(
                dataRootPath: NSTemporaryDirectory(),
                deviceFriendlyName: "Ready Test",
                transportMode: .direct,
                logLevel: .info
            )
        ) { _, _, _ in }

        weak let weakRuntime = runtime
        let session = try ReadySteamClientSession(
            runtime: try XCTUnwrap(runtime),
            configuration: SessionConfiguration(
                profileUUID: profileUUID,
                generationUUID: generationUUID
            )
        )

        // Duplicate (profileUUID, generationUUID) must fail with .busy
        do {
            _ = try ReadySteamClientSession(
                runtime: try XCTUnwrap(runtime),
                configuration: SessionConfiguration(
                    profileUUID: profileUUID,
                    generationUUID: generationUUID
                )
            )
            XCTFail("Expected .busy for duplicate (profileUUID, generationUUID)")
        } catch let error as ReadySteamError {
            XCTAssertEqual(error.code, .busy)
        }

        // Distinct generationUUID with same profileUUID succeeds
        let secondarySession = try ReadySteamClientSession(
            runtime: try XCTUnwrap(runtime),
            configuration: SessionConfiguration(
                profileUUID: profileUUID,
                generationUUID: UUID()
            )
        )
        await secondarySession.shutdown()

        runtime = nil
        // Session retains runtime strongly until session shutdown/deinit completes.
        XCTAssertNotNil(weakRuntime)

        // Immediate cancellation before/during async call (offline-safe, zero network)
        let cancelledTask = Task {
            try await session.goOffline()
        }
        cancelledTask.cancel()
        _ = try? await cancelledTask.value

        // Offline snapshot & epoch fencing on goOffline() and logout()
        let initialSnapshot = try await session.snapshot()
        XCTAssertEqual(initialSnapshot.connectionState, .offline)
        XCTAssertGreaterThanOrEqual(initialSnapshot.sessionEpoch, 1)

        try await session.goOffline()
        let afterOffline = try await session.snapshot()
        XCTAssertEqual(afterOffline.connectionState, .offline)
        XCTAssertGreaterThan(afterOffline.sessionEpoch, initialSnapshot.sessionEpoch)

        try await session.logout(forgetCredentials: false)
        let afterLogout = try await session.snapshot()
        XCTAssertEqual(afterLogout.connectionState, .loggedOut)
        XCTAssertGreaterThan(afterLogout.sessionEpoch, afterOffline.sessionEpoch)

        // Invalid-arg checks (validated synchronously before spawning workers or hitting network)
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.beginCredentialsAuth(username: "", password: "p")
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.beginCredentialsAuth(username: "u", password: "")
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.connect(username: "", refreshToken: "t")
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.connect(username: "u", refreshToken: "")
        }
        await assertThrowsReadySteamError(.invalidArg) {
            try await session.submitGuardCode(challengeID: "", code: "12345")
        }
        await assertThrowsReadySteamError(.invalidArg) {
            try await session.submitGuardCode(challengeID: "c", code: "bad!")
        }

        // Offline error paths (no network calls)
        await assertThrowsReadySteamError(.authRequired) {
            try await session.submitGuardCode(challengeID: "c", code: "12345")
        }
        await assertThrowsReadySteamError(.authRequired) {
            _ = try await session.reconnect()
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.fetchLibrary(paged: true)
        }
        await assertThrowsReadySteamError(.notOnline) {
            for try await _ in session.libraryPages() {}
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.fetchFriends(offset: 0, limit: 50)
        }
        await assertThrowsReadySteamError(.notOnline) {
            try await session.setPresence(.online)
        }

        // Phase 3-4 wired offline & validation checks (no network calls)
        let validPeerSteamID: UInt64 = 76_561_198_000_000_001
        let validSHA1Hex = "da39a3ee5e6b4b0d3255bfef95601890afd80709"

        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.fetchCatalogDetails(appID: 0)
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.fetchCatalogDetails(appID: 440)
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.authorizeGame(appID: 0)
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.authorizeGame(appID: 440)
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.getInstallSizeOverview(InstallPlanRequest(appID: 0))
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.getInstallSizeOverview(InstallPlanRequest(appID: 440))
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.buildInstallPlan(InstallPlanRequest(appID: 440), verifyDepotKeys: true)
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.setPersonaName("")
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.setPersonaName("Ready")
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.friendAction(.add, targetSteamID: 1)
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.friendAction(.add, targetSteamID: validPeerSteamID)
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.getPrivacy()
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.getPresence()
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.chatHistory(peerSteamID: 1)
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.chatHistory(peerSteamID: validPeerSteamID)
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.chatSend(peerSteamID: 1, text: "hi")
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.chatSend(peerSteamID: validPeerSteamID, messageUUID: "not-a-uuid", text: "hi")
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.chatSend(peerSteamID: validPeerSteamID, text: "hi")
        }
        await assertThrowsReadySteamError(.invalidArg) {
            try await session.requestRichPresence(peerSteamID: 1)
        }
        await assertThrowsReadySteamError(.notOnline) {
            try await session.requestRichPresence(peerSteamID: validPeerSteamID)
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.getGameJoinState(appID: 0)
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.getGameJoinState(appID: 440)
        }
        await assertThrowsReadySteamError(.invalidArg) {
            try await session.inviteToGame(peerSteamID: 1, appID: 440)
        }
        await assertThrowsReadySteamError(.notOnline) {
            try await session.inviteToGame(peerSteamID: validPeerSteamID, appID: 440)
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.prepareJoin(inviteID: "")
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.prepareJoin(inviteID: "inv")
        }
        await assertThrowsReadySteamError(.invalidArg) {
            try await session.dismissInvite(inviteID: "")
        }
        await assertThrowsReadySteamError(.notOnline) {
            try await session.dismissInvite(inviteID: "inv")
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.fetchAchievements(appID: 0)
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.fetchAchievements(appID: 440)
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.cloudList(appID: 0)
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.cloudList(appID: 440)
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.cloudDownload(appID: 440, name: "a.bin", expectedSHA1Hex: "0", destinationPath: "/tmp/a")
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.cloudDownload(appID: 440, name: "a.bin", expectedSHA1Hex: validSHA1Hex, destinationPath: "/tmp/a")
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await session.cloudUpload(appID: 440, name: "a.bin", expectedRemoteSHA1Hex: "0", sourcePath: "/tmp/a", backupPath: "/tmp/b")
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await session.cloudUpload(appID: 440, name: "a.bin", expectedRemoteSHA1Hex: validSHA1Hex, sourcePath: "/tmp/a", backupPath: "/tmp/b")
        }

        // Pre-cancelled Task on wired Phase 3-4 entrypoint fails cleanly without hanging
        let cancelledCatalogTask = Task {
            try await session.fetchCatalogDetails(appID: 440)
        }
        cancelledCatalogTask.cancel()
        _ = try? await cancelledCatalogTask.value

        // Double shutdown safety & post-shutdown .notInitialized
        await session.shutdown()
        await session.shutdown()
        await assertThrowsReadySteamError(.notInitialized) {
            _ = try await session.snapshot()
        }
        await assertThrowsReadySteamError(.notInitialized) {
            try await session.goOffline()
        }
    }

    func testReadySteamClientFacadeAndIpcValidation() async throws {
        // IPC validation checks
        let ipcRuntime = try ReadySteamRuntime(
            configuration: RuntimeConfiguration(transportMode: .ipc, logLevel: .warn)
        )
        defer { ipcRuntime.shutdown() }

        XCTAssertThrowsError(
            try ReadySteamClientSession(
                runtime: ipcRuntime,
                configuration: SessionConfiguration(profileUUID: UUID(), ipcSocketPath: "/tmp/none.sock"),
                ipcSecret: Data(repeating: 1, count: 16)
            )
        ) { error in
            XCTAssertEqual((error as? ReadySteamError)?.code, .invalidArg)
        }

        XCTAssertThrowsError(
            try ReadySteamClient(transportMode: .ipc, ipcSocketPath: "/tmp/none.sock")
        ) { error in
            XCTAssertEqual((error as? ReadySteamError)?.code, .authRequired)
        }

        // High-level ReadySteamClient facade offline lifecycle
        let client = try ReadySteamClient()
        try await client.connect()
        let account = try await client.currentAccount()
        XCTAssertNil(account)

        await assertThrowsReadySteamError(.notOnline) {
            _ = try await client.library()
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await client.friends()
        }
        await assertThrowsReadySteamError(.notOnline) {
            _ = try await client.prepareGame(appID: 1551360, platform: .windows, architecture: .x86_64)
        }
        await assertThrowsReadySteamError(.invalidArg) {
            _ = try await client.prepareGame(appID: 0, platform: .windows, architecture: .x86_64)
        }

        await client.shutdown()
        await assertThrowsReadySteamError(.notInitialized) {
            try await client.connect()
        }
    }

    private func assertThrowsReadySteamError(
        _ expectedCode: ReadySteamErrorCode,
        file: StaticString = #filePath,
        line: UInt = #line,
        operation: () async throws -> Void
    ) async {
        do {
            try await operation()
            XCTFail("Expected ReadySteamError(\(expectedCode)), but succeeded", file: file, line: line)
        } catch let error as ReadySteamError {
            XCTAssertEqual(error.code, expectedCode, file: file, line: line)
        } catch {
            XCTFail("Expected ReadySteamError(\(expectedCode)), got \(error)", file: file, line: line)
        }
    }

    // MARK: - Helpers

    private func makeEvent(kind: rs_event_kind_t, sequence: UInt64, epoch: UInt64) -> rs_event_t {
        var event = rs_event_t()
        event.header = makeStructHeader(rs_event_t.self)
        event.kind = kind
        event.sequence = sequence
        event.session_epoch = epoch
        return event
    }

    private func writeCString<T>(_ string: String, into tuple: inout T) {
        withUnsafeMutableBytes(of: &tuple) { raw in
            raw.initializeMemory(as: UInt8.self, repeating: 0)
            let utf8 = Array(string.utf8)
            let count = min(utf8.count, max(0, raw.count - 1))
            for idx in 0..<count {
                raw[idx] = utf8[idx]
            }
        }
    }
}
