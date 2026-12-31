// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>

namespace readysteam::protocol {

inline constexpr uint32_t kEMsgProtoMask = 0x80000000u;
inline constexpr uint32_t kEMsgMask = ~kEMsgProtoMask;

// Verified against pinned SteamKit2 3.5.1-Alpha.1 (Resources/SteamLanguage/emsg.steamd).
enum class EMsg : uint32_t {
    Invalid = 0,
    Multi = 1,
    ProtobufWrapped = 2,

    DestJobFailed = 113,
    JobHeartbeat = 123,

    ServiceMethod = 146,
    ServiceMethodResponse = 147,
    TimestampRequest = 149,
    TimestampResponse = 150,
    ServiceMethodCallFromClient = 151,
    ServiceMethodSendToClient = 152,

    ClientHeartBeat = 703,
    ClientLogOff = 706,
    ClientRemoveFriend = 714,
    ClientGamesPlayedNoDataBlob = 715,
    ClientChangeStatus = 716,
    ClientFriendMsg = 718,
    ClientGamesPlayed = 742,
    ClientLogOnResponse = 751,
    ClientLoggedOff = 757,
    ClientNOP = 765,
    ClientPersonaState = 766,
    ClientFriendsList = 767,
    ClientAccountInfo = 768,
    ClientLicenseList = 780,
    ClientAddFriend = 791,
    ClientAddFriendResponse = 792,
    ClientChatActionResult = 814,
    ClientRequestFriendData = 815,
    ClientSessionToken = 850,
    ClientSetIgnoreFriend = 855,
    ClientSetIgnoreFriendResponse = 856,
    ClientGetAppOwnershipTicket = 857,
    ClientGetAppOwnershipTicketResponse = 858,

    ChannelEncryptRequest = 1303,
    ChannelEncryptResponse = 1304,
    ChannelEncryptResult = 1305,

    ClientGamesPlayedWithDataBlob = 5410,
    ClientFriendMsgIncoming = 5427,
    ClientGetDepotDecryptionKey = 5438,
    ClientGetDepotDecryptionKeyResponse = 5439,
    ClientNewLoginKey = 5463,
    ClientNewLoginKeyAccepted = 5464,
    ClientRequestedClientStats = 5480,
    ClientServerUnavailable = 5500,
    ClientSubscribeToPersonaFeed = 5512,
    ClientLogon = 5514,
    ClientFriendMsgEchoToSender = 5578,
    ClientPersonaChangeResponse = 5584,

    ClientMMSInviteToLobby = 6621,

    ClientInviteToGame = 7005,

    ClientRichPresenceUpload = 7501,
    ClientRichPresenceRequest = 7502,
    ClientRichPresenceInfo = 7503,

    ClientPICSChangesSinceRequest = 8901,
    ClientPICSChangesSinceResponse = 8902,
    ClientPICSProductInfoRequest = 8903,
    ClientPICSProductInfoResponse = 8904,
    ClientPICSAccessTokenRequest = 8905,
    ClientPICSAccessTokenResponse = 8906,

    ClientPlayingSessionState = 9600,
    ClientKickPlayingSession = 9601,

    ClientServerTimestampRequest = 9802,
    ClientServerTimestampResponse = 9803,
    ServiceMethodCallFromClientNonAuthed = 9804,
    ClientHello = 9805,
};

inline constexpr EMsg strip_proto_mask(uint32_t raw_emsg) noexcept {
    return static_cast<EMsg>(raw_emsg & kEMsgMask);
}

inline constexpr bool is_proto_emsg(uint32_t raw_emsg) noexcept {
    return (raw_emsg & kEMsgProtoMask) != 0u;
}

inline constexpr uint32_t with_proto_mask(EMsg emsg, bool proto = true) noexcept {
    const uint32_t raw = static_cast<uint32_t>(emsg) & kEMsgMask;
    return proto ? (raw | kEMsgProtoMask) : raw;
}

inline const char* emsg_name(EMsg emsg) noexcept {
    switch (emsg) {
        case EMsg::Invalid: return "Invalid";
        case EMsg::Multi: return "Multi";
        case EMsg::ProtobufWrapped: return "ProtobufWrapped";
        case EMsg::DestJobFailed: return "DestJobFailed";
        case EMsg::JobHeartbeat: return "JobHeartbeat";
        case EMsg::ServiceMethod: return "ServiceMethod";
        case EMsg::ServiceMethodResponse: return "ServiceMethodResponse";
        case EMsg::TimestampRequest: return "TimestampRequest";
        case EMsg::TimestampResponse: return "TimestampResponse";
        case EMsg::ServiceMethodCallFromClient: return "ServiceMethodCallFromClient";
        case EMsg::ServiceMethodSendToClient: return "ServiceMethodSendToClient";
        case EMsg::ClientHeartBeat: return "ClientHeartBeat";
        case EMsg::ClientLogOff: return "ClientLogOff";
        case EMsg::ClientRemoveFriend: return "ClientRemoveFriend";
        case EMsg::ClientGamesPlayedNoDataBlob: return "ClientGamesPlayedNoDataBlob";
        case EMsg::ClientChangeStatus: return "ClientChangeStatus";
        case EMsg::ClientFriendMsg: return "ClientFriendMsg";
        case EMsg::ClientGamesPlayed: return "ClientGamesPlayed";
        case EMsg::ClientLogOnResponse: return "ClientLogOnResponse";
        case EMsg::ClientLoggedOff: return "ClientLoggedOff";
        case EMsg::ClientNOP: return "ClientNOP";
        case EMsg::ClientPersonaState: return "ClientPersonaState";
        case EMsg::ClientFriendsList: return "ClientFriendsList";
        case EMsg::ClientAccountInfo: return "ClientAccountInfo";
        case EMsg::ClientLicenseList: return "ClientLicenseList";
        case EMsg::ClientAddFriend: return "ClientAddFriend";
        case EMsg::ClientAddFriendResponse: return "ClientAddFriendResponse";
        case EMsg::ClientChatActionResult: return "ClientChatActionResult";
        case EMsg::ClientRequestFriendData: return "ClientRequestFriendData";
        case EMsg::ClientSessionToken: return "ClientSessionToken";
        case EMsg::ClientSetIgnoreFriend: return "ClientSetIgnoreFriend";
        case EMsg::ClientSetIgnoreFriendResponse: return "ClientSetIgnoreFriendResponse";
        case EMsg::ClientGetAppOwnershipTicket: return "ClientGetAppOwnershipTicket";
        case EMsg::ClientGetAppOwnershipTicketResponse: return "ClientGetAppOwnershipTicketResponse";
        case EMsg::ChannelEncryptRequest: return "ChannelEncryptRequest";
        case EMsg::ChannelEncryptResponse: return "ChannelEncryptResponse";
        case EMsg::ChannelEncryptResult: return "ChannelEncryptResult";
        case EMsg::ClientGamesPlayedWithDataBlob: return "ClientGamesPlayedWithDataBlob";
        case EMsg::ClientFriendMsgIncoming: return "ClientFriendMsgIncoming";
        case EMsg::ClientGetDepotDecryptionKey: return "ClientGetDepotDecryptionKey";
        case EMsg::ClientGetDepotDecryptionKeyResponse: return "ClientGetDepotDecryptionKeyResponse";
        case EMsg::ClientNewLoginKey: return "ClientNewLoginKey";
        case EMsg::ClientNewLoginKeyAccepted: return "ClientNewLoginKeyAccepted";
        case EMsg::ClientRequestedClientStats: return "ClientRequestedClientStats";
        case EMsg::ClientServerUnavailable: return "ClientServerUnavailable";
        case EMsg::ClientSubscribeToPersonaFeed: return "ClientSubscribeToPersonaFeed";
        case EMsg::ClientLogon: return "ClientLogon";
        case EMsg::ClientFriendMsgEchoToSender: return "ClientFriendMsgEchoToSender";
        case EMsg::ClientPersonaChangeResponse: return "ClientPersonaChangeResponse";
        case EMsg::ClientMMSInviteToLobby: return "ClientMMSInviteToLobby";
        case EMsg::ClientInviteToGame: return "ClientInviteToGame";
        case EMsg::ClientRichPresenceUpload: return "ClientRichPresenceUpload";
        case EMsg::ClientRichPresenceRequest: return "ClientRichPresenceRequest";
        case EMsg::ClientRichPresenceInfo: return "ClientRichPresenceInfo";
        case EMsg::ClientPICSChangesSinceRequest: return "ClientPICSChangesSinceRequest";
        case EMsg::ClientPICSChangesSinceResponse: return "ClientPICSChangesSinceResponse";
        case EMsg::ClientPICSProductInfoRequest: return "ClientPICSProductInfoRequest";
        case EMsg::ClientPICSProductInfoResponse: return "ClientPICSProductInfoResponse";
        case EMsg::ClientPICSAccessTokenRequest: return "ClientPICSAccessTokenRequest";
        case EMsg::ClientPICSAccessTokenResponse: return "ClientPICSAccessTokenResponse";
        case EMsg::ClientPlayingSessionState: return "ClientPlayingSessionState";
        case EMsg::ClientKickPlayingSession: return "ClientKickPlayingSession";
        case EMsg::ClientServerTimestampRequest: return "ClientServerTimestampRequest";
        case EMsg::ClientServerTimestampResponse: return "ClientServerTimestampResponse";
        case EMsg::ServiceMethodCallFromClientNonAuthed: return "ServiceMethodCallFromClientNonAuthed";
        case EMsg::ClientHello: return "ClientHello";
    }
    return "Unknown";
}

} // namespace readysteam::protocol
