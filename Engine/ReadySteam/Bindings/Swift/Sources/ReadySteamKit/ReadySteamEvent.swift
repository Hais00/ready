// SPDX-License-Identifier: GPL-3.0-only

import Foundation
import ReadySteam

public struct StateChangedEvent: Sendable, Equatable {
    public let sequence: UInt64
    public let sessionEpoch: UInt64
    public let state: ConnectionState
    public let resultContext: ConnectionResultContext
    public let steamEResult: UInt32
    public let invalidateCredentials: Bool
    public let retryAfterSec: Double
    public let reason: String

    public init(
        sequence: UInt64,
        sessionEpoch: UInt64,
        state: ConnectionState,
        resultContext: ConnectionResultContext,
        steamEResult: UInt32,
        invalidateCredentials: Bool,
        retryAfterSec: Double,
        reason: String
    ) {
        self.sequence = sequence
        self.sessionEpoch = sessionEpoch
        self.state = state
        self.resultContext = resultContext
        self.steamEResult = steamEResult
        self.invalidateCredentials = invalidateCredentials
        self.retryAfterSec = retryAfterSec
        self.reason = reason
    }
}

public struct QRChallengeEvent: Sendable, Equatable {
    public let sequence: UInt64
    public let sessionEpoch: UInt64
    public let requestID: UInt64
    public let url: String

    public init(sequence: UInt64, sessionEpoch: UInt64, requestID: UInt64, url: String) {
        self.sequence = sequence
        self.sessionEpoch = sessionEpoch
        self.requestID = requestID
        self.url = url
    }
}

public struct GuardChallengeEvent: Sendable, Equatable {
    public let sequence: UInt64
    public let sessionEpoch: UInt64
    public let requestID: UInt64
    public let method: GuardMethod
    public let offeredMethods: [GuardMethod]
    public let qrScanned: Bool
    public let previousIncorrect: Bool
    public let challengeID: String
    public let instructions: String

    public init(
        sequence: UInt64,
        sessionEpoch: UInt64,
        requestID: UInt64,
        method: GuardMethod,
        offeredMethods: [GuardMethod] = [],
        qrScanned: Bool = false,
        previousIncorrect: Bool,
        challengeID: String,
        instructions: String
    ) {
        self.sequence = sequence
        self.sessionEpoch = sessionEpoch
        self.requestID = requestID
        self.method = method
        self.offeredMethods = offeredMethods
        self.qrScanned = qrScanned
        self.previousIncorrect = previousIncorrect
        self.challengeID = challengeID
        self.instructions = instructions
    }
}

public struct CredentialsMintedEvent: Sendable, Equatable, CustomStringConvertible, CustomDebugStringConvertible {
    public let sequence: UInt64
    public let sessionEpoch: UInt64
    public let requestID: UInt64
    public let username: String
    public let refreshToken: String

    public init(
        sequence: UInt64,
        sessionEpoch: UInt64,
        requestID: UInt64,
        username: String,
        refreshToken: String
    ) {
        self.sequence = sequence
        self.sessionEpoch = sessionEpoch
        self.requestID = requestID
        self.username = username
        self.refreshToken = refreshToken
    }

    public var description: String {
        "CredentialsMintedEvent(sequence: \(sequence), sessionEpoch: \(sessionEpoch), requestID: \(requestID), username: \(username), refreshToken: <redacted>)"
    }

    public var debugDescription: String { description }
}

public struct PersonaUpdatedEvent: Sendable, Equatable {
    public let sequence: UInt64
    public let sessionEpoch: UInt64
    public let account: AccountInfo

    public init(sequence: UInt64, sessionEpoch: UInt64, account: AccountInfo) {
        self.sequence = sequence
        self.sessionEpoch = sessionEpoch
        self.account = account
    }
}

public struct FriendsUpdatedEvent: Sendable, Equatable {
    public let sequence: UInt64
    public let sessionEpoch: UInt64
    public let changed: Bool
    public let incremental: Bool
    public let friends: [FriendInfo]

    public init(
        sequence: UInt64,
        sessionEpoch: UInt64,
        changed: Bool,
        incremental: Bool,
        friends: [FriendInfo]
    ) {
        self.sequence = sequence
        self.sessionEpoch = sessionEpoch
        self.changed = changed
        self.incremental = incremental
        self.friends = friends
    }
}

public struct PlayingSessionChangedEvent: Sendable, Equatable {
    public let sequence: UInt64
    public let sessionEpoch: UInt64
    public let playingSession: PlayingSession

    public init(sequence: UInt64, sessionEpoch: UInt64, playingSession: PlayingSession) {
        self.sequence = sequence
        self.sessionEpoch = sessionEpoch
        self.playingSession = playingSession
    }
}

public struct ChatMessageEvent: Sendable, Equatable {
    public let sequence: UInt64
    public let sessionEpoch: UInt64
    public let message: ChatMessage

    public init(sequence: UInt64, sessionEpoch: UInt64, message: ChatMessage) {
        self.sequence = sequence
        self.sessionEpoch = sessionEpoch
        self.message = message
    }
}

public struct ChatTypingEvent: Sendable, Equatable {
    public let sequence: UInt64
    public let sessionEpoch: UInt64
    public let friendSteamID: UInt64

    public init(sequence: UInt64, sessionEpoch: UInt64, friendSteamID: UInt64) {
        self.sequence = sequence
        self.sessionEpoch = sessionEpoch
        self.friendSteamID = friendSteamID
    }
}

public struct GameInviteEvent: Sendable, Equatable {
    public let sequence: UInt64
    public let sessionEpoch: UInt64
    public let invite: GameInvite

    public init(sequence: UInt64, sessionEpoch: UInt64, invite: GameInvite) {
        self.sequence = sequence
        self.sessionEpoch = sessionEpoch
        self.invite = invite
    }
}

public struct RichPresenceUpdatedEvent: Sendable, Equatable {
    public let sequence: UInt64
    public let sessionEpoch: UInt64
    public let entry: RichPresenceEntry

    public init(sequence: UInt64, sessionEpoch: UInt64, entry: RichPresenceEntry) {
        self.sequence = sequence
        self.sessionEpoch = sessionEpoch
        self.entry = entry
    }
}

public struct HeartbeatEvent: Sendable, Equatable {
    public let sequence: UInt64
    public let sessionEpoch: UInt64
    public let state: ConnectionState

    public init(sequence: UInt64, sessionEpoch: UInt64, state: ConnectionState) {
        self.sequence = sequence
        self.sessionEpoch = sessionEpoch
        self.state = state
    }
}

/// Unsolicited session events covering all 12 `RS_EVENT_*` event kinds.
public enum ReadySteamEvent: Sendable, Equatable {
    case stateChanged(StateChangedEvent)
    case qrChallenge(QRChallengeEvent)
    case guardChallenge(GuardChallengeEvent)
    case credentialsMinted(CredentialsMintedEvent)
    case personaUpdated(PersonaUpdatedEvent)
    case friendsUpdated(FriendsUpdatedEvent)
    case playingSessionChanged(PlayingSessionChangedEvent)
    case chatMessage(ChatMessageEvent)
    case chatTyping(ChatTypingEvent)
    case gameInvite(GameInviteEvent)
    case richPresenceUpdated(RichPresenceUpdatedEvent)
    case heartbeat(HeartbeatEvent)

    public var sequence: UInt64 {
        switch self {
        case .stateChanged(let value): return value.sequence
        case .qrChallenge(let value): return value.sequence
        case .guardChallenge(let value): return value.sequence
        case .credentialsMinted(let value): return value.sequence
        case .personaUpdated(let value): return value.sequence
        case .friendsUpdated(let value): return value.sequence
        case .playingSessionChanged(let value): return value.sequence
        case .chatMessage(let value): return value.sequence
        case .chatTyping(let value): return value.sequence
        case .gameInvite(let value): return value.sequence
        case .richPresenceUpdated(let value): return value.sequence
        case .heartbeat(let value): return value.sequence
        }
    }

    public var sessionEpoch: UInt64 {
        switch self {
        case .stateChanged(let value): return value.sessionEpoch
        case .qrChallenge(let value): return value.sessionEpoch
        case .guardChallenge(let value): return value.sessionEpoch
        case .credentialsMinted(let value): return value.sessionEpoch
        case .personaUpdated(let value): return value.sessionEpoch
        case .friendsUpdated(let value): return value.sessionEpoch
        case .playingSessionChanged(let value): return value.sessionEpoch
        case .chatMessage(let value): return value.sessionEpoch
        case .chatTyping(let value): return value.sessionEpoch
        case .gameInvite(let value): return value.sessionEpoch
        case .richPresenceUpdated(let value): return value.sessionEpoch
        case .heartbeat(let value): return value.sessionEpoch
        }
    }

    internal init?(cEvent: rs_event_t) {
        let seq = cEvent.sequence
        let epoch = cEvent.session_epoch
        switch cEvent.kind {
        case RS_EVENT_STATE:
            let s = cEvent.data.state
            self = .stateChanged(StateChangedEvent(
                sequence: seq,
                sessionEpoch: epoch,
                state: ConnectionState(rawCValue: s.state),
                resultContext: ConnectionResultContext(rawCValue: s.result_context),
                steamEResult: s.steam_eresult,
                invalidateCredentials: s.invalidate_credentials,
                retryAfterSec: s.retry_after_sec,
                reason: decodeFixedCString(s.reason)
            ))
        case RS_EVENT_QR_CHALLENGE:
            let q = cEvent.data.qr_challenge
            self = .qrChallenge(QRChallengeEvent(
                sequence: seq,
                sessionEpoch: epoch,
                requestID: q.request_id,
                url: String(cString: q.url)
            ))
        case RS_EVENT_GUARD_CHALLENGE:
            let g = cEvent.data.guard_challenge
            self = .guardChallenge(GuardChallengeEvent(
                sequence: seq,
                sessionEpoch: epoch,
                requestID: g.request_id,
                method: GuardMethod(rawCValue: g.method),
                offeredMethods: [GuardMethod.deviceConfirmation, .deviceCode, .emailCode].filter {
                    g.reserved.0 & (1 << $0.rawValue) != 0
                },
                qrScanned: g.reserved.1 == 1,
                previousIncorrect: g.previous_incorrect,
                challengeID: decodeFixedCString(g.challenge_id),
                instructions: decodeFixedCString(g.instructions)
            ))
        case RS_EVENT_CREDENTIALS:
            let c = cEvent.data.credentials
            self = .credentialsMinted(CredentialsMintedEvent(
                sequence: seq,
                sessionEpoch: epoch,
                requestID: c.request_id,
                username: String(cString: c.username),
                refreshToken: String(cString: c.refresh_token)
            ))
        case RS_EVENT_PERSONA:
            self = .personaUpdated(PersonaUpdatedEvent(
                sequence: seq,
                sessionEpoch: epoch,
                account: AccountInfo(cValue: cEvent.data.persona.account)
            ))
        case RS_EVENT_FRIENDS:
            let f = cEvent.data.friends
            let list: [FriendInfo]
            if let ptr = f.friends, f.count > 0 {
                list = UnsafeBufferPointer(start: ptr, count: Int(f.count)).map(FriendInfo.init(cValue:))
            } else {
                list = []
            }
            self = .friendsUpdated(FriendsUpdatedEvent(
                sequence: seq,
                sessionEpoch: epoch,
                changed: f.changed,
                incremental: f.incremental,
                friends: list
            ))
        case RS_EVENT_PLAYING_SESSION:
            self = .playingSessionChanged(PlayingSessionChangedEvent(
                sequence: seq,
                sessionEpoch: epoch,
                playingSession: PlayingSession(cValue: cEvent.data.playing_session.playing_session)
            ))
        case RS_EVENT_CHAT_MESSAGE:
            self = .chatMessage(ChatMessageEvent(
                sequence: seq,
                sessionEpoch: epoch,
                message: ChatMessage(cValue: cEvent.data.chat_message.message)
            ))
        case RS_EVENT_CHAT_TYPING:
            self = .chatTyping(ChatTypingEvent(
                sequence: seq,
                sessionEpoch: epoch,
                friendSteamID: cEvent.data.chat_typing.friend_steam_id
            ))
        case RS_EVENT_GAME_INVITE:
            self = .gameInvite(GameInviteEvent(
                sequence: seq,
                sessionEpoch: epoch,
                invite: GameInvite(cValue: cEvent.data.game_invite.invite)
            ))
        case RS_EVENT_RICH_PRESENCE:
            self = .richPresenceUpdated(RichPresenceUpdatedEvent(
                sequence: seq,
                sessionEpoch: epoch,
                entry: RichPresenceEntry(cValue: cEvent.data.rich_presence.entry)
            ))
        case RS_EVENT_HEARTBEAT:
            let h = cEvent.data.heartbeat
            self = .heartbeat(HeartbeatEvent(
                sequence: h.sequence != 0 ? h.sequence : seq,
                sessionEpoch: h.session_epoch != 0 ? h.session_epoch : epoch,
                state: ConnectionState(rawCValue: h.state)
            ))
        default:
            return nil
        }
    }
}
