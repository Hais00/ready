// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <ReadySteam/ReadySteamTypes.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace readysteam::transport::ipc {

inline constexpr std::array<uint8_t, 4> kIpcMagic = {'R', 'D', 'S', 'M'};
inline constexpr uint16_t kIpcProtocolVersion = 1;
inline constexpr size_t kIpcHeaderBytes = 48;
inline constexpr size_t kIpcHmacBytes = 32;
inline constexpr size_t kIpcSecretBytes = 32;
inline constexpr uint32_t kIpcMaxPayloadBytes = 4u * 1024u * 1024u; // 4 MiB

inline constexpr uint16_t kIpcFlagNone = 0;
inline constexpr uint16_t kIpcFlagResponse = 1u << 0;
inline constexpr uint16_t kIpcFlagEvent = 1u << 1;
inline constexpr uint16_t kIpcFlagError = 1u << 2;
inline constexpr uint16_t kIpcFlagMore = 1u << 3;

enum class IpcMsgType : uint32_t {
    Invalid = 0,
    Ping = 1,
    Pong = 2,
    Cancel = 3, // MSG_CANCEL: payload is 8-byte LE target_request_id
    Event = 4,
    Error = 5,
    Handshake = 6,

    AuthBeginQr = 100,
    AuthBeginCredentials = 101,
    AuthSubmitGuard = 102,
    SessionConnect = 103,
    SessionReconnect = 104,
    SessionGoOffline = 105,
    SessionLogout = 106,
    SessionGetSnapshot = 107,
    LibraryFetch = 108,
    FriendsFetch = 109,
    SocialSetPresence = 110,
    CatalogFetchDetails = 111,
    LicensingAuthorizeGame = 112,
    ContentInstallOverview = 113,
    ContentBuildInstallPlan = 114,
    LibraryFetchStream = 115,
    AuthSelectGuard = 116,
    SocialSetPersonaName = 120,
    SocialFriendAction = 121,
    SocialGetPrivacy = 122,
    SocialGetPresence = 123,
    SocialChatHistory = 124,
    SocialChatSend = 125,
    SocialRichPresence = 126,
    SocialJoinState = 127,
    SocialInvite = 128,
    SocialPrepareJoin = 129,
    SocialDismissInvite = 130,
    AchievementsFetch = 131,
    CloudList = 132,
    CloudDownload = 133,
    CloudUpload = 134,

    UserBase = 1000,
};

inline constexpr uint32_t MSG_CANCEL = static_cast<uint32_t>(IpcMsgType::Cancel);

struct IpcFrameHeader {
    std::array<uint8_t, 4> magic{kIpcMagic};
    uint16_t protocol_version{kIpcProtocolVersion};
    uint16_t flags{kIpcFlagNone};
    uint32_t msg_type{0};
    uint32_t payload_length{0};
    uint64_t request_id{0};
    uint64_t session_epoch{0};
    std::array<uint8_t, 16> profile_uuid{};

    bool is_response() const noexcept { return (flags & kIpcFlagResponse) != 0; }
    bool is_event() const noexcept { return (flags & kIpcFlagEvent) != 0; }
    bool is_error() const noexcept { return (flags & kIpcFlagError) != 0; }
    bool has_more() const noexcept { return (flags & kIpcFlagMore) != 0; }
};

struct IpcFrame {
    IpcFrameHeader header;
    std::vector<uint8_t> payload;
};

enum class IpcDecodeStatus {
    Valid = 0,
    Truncated,
    BadMagic,
    BadVersion,
    BadFlags,
    OversizePayload,
    BadHmac,
    InvalidSecret,
    InternalError,
};

struct IpcErrorPayload {
    rs_error_t error{RS_ERR_INTERNAL};
    uint32_t steam_eresult{0};
    rs_failure_reason_t reason_enum{RS_FAIL_REASON_NONE};
    uint32_t retry_after_sec{0};
    std::string detail_code;
};

class IpcProtocol final {
public:
    static bool generate_session_secret(std::array<uint8_t, kIpcSecretBytes>& out_secret) noexcept;

    static bool encode_header(
        const IpcFrameHeader& header,
        std::span<uint8_t, kIpcHeaderBytes> out_bytes) noexcept;

    static IpcDecodeStatus decode_header(
        std::span<const uint8_t> bytes,
        IpcFrameHeader& out_header) noexcept;

    static bool encode_frame(
        const IpcFrameHeader& header,
        std::span<const uint8_t> payload,
        std::span<const uint8_t, kIpcSecretBytes> session_secret,
        std::vector<uint8_t>& out_wire);

    static IpcDecodeStatus decode_frame(
        std::span<const uint8_t> wire,
        std::span<const uint8_t, kIpcSecretBytes> session_secret,
        IpcFrame& out_frame);

    static bool verify_frame_hmac(
        std::span<const uint8_t> header_and_payload,
        std::span<const uint8_t, kIpcHmacBytes> mac_trailer,
        std::span<const uint8_t, kIpcSecretBytes> session_secret) noexcept;

    static std::vector<uint8_t> encode_cancel_payload(uint64_t target_request_id);
    static bool decode_cancel_payload(
        std::span<const uint8_t> payload,
        uint64_t& out_target_request_id) noexcept;

    static std::vector<uint8_t> encode_error_payload(const IpcErrorPayload& err);
    static bool decode_error_payload(
        std::span<const uint8_t> payload,
        IpcErrorPayload& out_err);

    static rs_result_info_t to_result_info(const IpcErrorPayload& err) noexcept;
};

} // namespace readysteam::transport::ipc
