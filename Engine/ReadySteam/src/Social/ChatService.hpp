// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Networking/SteamCMClient.hpp"
#include "Protocol/JobRegistry.hpp"
#include "Protocol/PacketFraming.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include "steammessages_friendmessages.steamclient.pb.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace readysteam::social {

struct ChatMessageRecord {
    uint64_t friend_steam_id{0};
    uint64_t sender_steam_id{0};
    uint32_t timestamp_unix{0};
    uint32_t ordinal{0};
    rs_chat_msg_state_t state{RS_CHAT_STATE_SERVER_CONFIRMED};
    bool outgoing{false};
    std::string message_id;
    std::string client_message_uuid;
    std::string text;
};

struct ChatHistoryResult {
    rs_error_t error{RS_OK};
    rs_result_info_t result_info{};
    uint64_t peer_steam_id{0};
    bool has_more{false};
    std::vector<ChatMessageRecord> messages;
};

struct ChatSendResult {
    rs_error_t error{RS_OK};
    rs_result_info_t result_info{};
    bool server_acknowledged{false};
    bool recipient_read{false};
    std::string client_message_id;
    ChatMessageRecord message;
};

struct IncomingChatEvent {
    bool is_typing{false};
    uint64_t friend_steam_id{0};
    ChatMessageRecord message;
};

struct TrackedChatMessage {
    std::string uuid;
    uint64_t peer_steam_id{0};
    uint32_t timestamp_unix{0};
    uint32_t ordinal{0};
    rs_chat_msg_state_t state{RS_CHAT_STATE_SENDING};
};

class ChatService final {
public:
    using FriendCheckFn = std::function<bool(uint64_t steam_id)>;
    using RpcSender = std::function<uint64_t(
        std::string_view method_name,
        std::span<const uint8_t> request_bytes,
        protocol::JobRegistry::Callback callback,
        std::chrono::milliseconds timeout)>;

    static constexpr size_t kMaxRecentMessages = 100;
    static constexpr size_t kMaxTrackedMessages = 1024;

    explicit ChatService(const core::Logger* logger = nullptr) noexcept : logger_(logger) {}

    void reset();

    // Pure validation & projection helpers (testable offline)
    static bool is_valid_utf8(std::string_view s) noexcept;
    static std::string clip_utf8(std::string_view s, size_t max_bytes);
    static bool is_valid_chat_text(std::string_view text) noexcept;
    static bool is_valid_message_uuid(std::string_view uuid) noexcept;
    static std::string make_message_id(
        uint64_t peer_steam_id,
        uint64_t sender_steam_id,
        uint32_t timestamp_unix,
        uint32_t ordinal);

    static ::CFriendMessages_GetRecentMessages_Request build_recent_messages_request(
        uint64_t self_steam_id,
        uint64_t peer_steam_id) noexcept;

    static ::CFriendMessages_SendMessage_Request build_send_message_request(
        uint64_t peer_steam_id,
        std::string_view text);

    static std::vector<ChatMessageRecord> project_recent_messages(
        uint64_t self_steam_id,
        uint64_t peer_steam_id,
        const ::CFriendMessages_GetRecentMessages_Response& response);

    static ChatMessageRecord project_sent_message(
        uint64_t self_steam_id,
        uint64_t peer_steam_id,
        std::string_view original_text,
        std::string_view client_message_uuid,
        const ::CFriendMessages_SendMessage_Response& response);

    static bool project_incoming_notification(
        uint64_t self_steam_id,
        const ::CFriendMessages_IncomingMessage_Notification& notification,
        IncomingChatEvent& out_event);

    // Processes FriendMessagesClient.IncomingMessage#1 packets
    bool on_packet(
        uint64_t self_steam_id,
        const protocol::DecodedPacket& pkt,
        const FriendCheckFn& is_friend,
        IncomingChatEvent& out_event);

    // Live RPCs
    ChatHistoryResult get_recent_messages(
        networking::SteamCMClient& cm_client,
        uint64_t self_steam_id,
        uint64_t peer_steam_id,
        const FriendCheckFn& is_friend,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15),
        const RpcSender& custom_rpc = {});

    ChatSendResult send_message(
        networking::SteamCMClient& cm_client,
        uint64_t self_steam_id,
        uint64_t peer_steam_id,
        std::string_view message_uuid,
        std::string_view text,
        const FriendCheckFn& is_friend,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15),
        const RpcSender& custom_rpc = {});

    // Tracking inspection
    std::optional<TrackedChatMessage> lookup_tracked(std::string_view uuid) const;
    uint32_t last_ordinal(uint64_t peer_steam_id) const;

private:
    void track_uuid(const TrackedChatMessage& entry);
    void record_ordinal(uint64_t peer_steam_id, uint32_t ordinal);

    const core::Logger* logger_{nullptr};
    mutable std::mutex mutex_;
    std::unordered_map<std::string, TrackedChatMessage> tracked_by_uuid_;
    std::deque<std::string> tracked_order_;
    std::unordered_map<uint64_t, uint32_t> last_ordinal_by_peer_;
};

} // namespace readysteam::social
