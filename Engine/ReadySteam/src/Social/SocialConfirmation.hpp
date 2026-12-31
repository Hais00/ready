// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Networking/SteamCMClient.hpp"
#include "Protocol/PacketFraming.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace readysteam::social {

struct SocialMutationResult {
    rs_error_t error{RS_OK};
    rs_result_info_t result_info{};
    rs_friend_action_t action{0};
    uint32_t steam_eresult{0};
    uint64_t target_steam_id{0};
    bool server_acknowledged{false};
    bool request_sent{false};
    bool pending{false};
    std::string status;
};

class SocialConfirmation final {
public:
    struct PendingSlot {
        std::string key;
        std::string operation;
        rs_friend_action_t action{0};
        std::string target_name;
        uint64_t target_steam_id{0};

        std::mutex mutex;
        std::condition_variable cv;
        bool done{false};
        bool cancelled_or_reset{false};
        bool failed{false};
        SocialMutationResult result{};
    };

    using RpcSender = std::function<uint64_t(
        std::string_view method_name,
        std::span<const uint8_t> request_bytes,
        protocol::JobRegistry::Callback callback,
        std::chrono::milliseconds timeout)>;

    explicit SocialConfirmation(const core::Logger* logger = nullptr) noexcept : logger_(logger) {}
    ~SocialConfirmation() { reset(); }

    SocialConfirmation(const SocialConfirmation&) = delete;
    SocialConfirmation& operator=(const SocialConfirmation&) = delete;

    // Validation helpers
    static bool is_valid_display_name(std::string_view display_name) noexcept;

    // Slot reservation & completion state machine (thread-safe, target-correlated)
    std::shared_ptr<PendingSlot> begin_persona_name(std::string display_name);
    std::shared_ptr<PendingSlot> begin_friend_action(rs_friend_action_t action, uint64_t target_steam_id);

    bool complete_slot(
        const std::shared_ptr<PendingSlot>& slot,
        uint32_t steam_eresult,
        std::string status,
        bool server_acknowledged = true,
        bool request_sent = true);

    bool fail_slot(const std::shared_ptr<PendingSlot>& slot);

    SocialMutationResult wait(
        const std::shared_ptr<PendingSlot>& slot,
        std::chrono::milliseconds timeout,
        std::atomic<bool>& cancel_flag);

    // Target-correlated callback handlers
    bool on_persona_change(std::string_view returned_name, uint32_t steam_eresult);
    bool on_friend_added(uint64_t steam_id, uint32_t steam_eresult);
    void on_relationships(
        bool incremental,
        const std::unordered_map<uint64_t, rs_friend_relationship_t>& relationships);

    // Processes EMsg::ClientPersonaChangeResponse, ClientAddFriendResponse, ClientFriendsList
    bool on_packet(const protocol::DecodedPacket& pkt, uint64_t self_steam_id);

    // Cancels all waiters and clears occupied slots (e.g. on disconnect/stop)
    void reset();

    bool has_pending_persona() const;
    bool has_pending_friend(uint64_t target_steam_id) const;
    size_t pending_count() const;

    // High-level CM operations
    SocialMutationResult set_persona_name(
        networking::SteamCMClient& cm_client,
        std::string_view display_name,
        std::string_view current_confirmed_name,
        rs_persona_state_t current_persona_state,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15));

    SocialMutationResult friend_action(
        networking::SteamCMClient& cm_client,
        rs_friend_action_t action,
        uint64_t self_steam_id,
        uint64_t target_steam_id,
        rs_friend_relationship_t current_relationship,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15),
        const RpcSender& custom_rpc = {});

private:
    static std::string persona_key() { return "persona"; }
    static std::string friend_key(uint64_t steam_id) { return "friend:" + std::to_string(steam_id); }

    const core::Logger* logger_{nullptr};
    mutable std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<PendingSlot>> slots_;
};

} // namespace readysteam::social
