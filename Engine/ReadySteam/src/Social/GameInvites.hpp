// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Networking/SteamCMClient.hpp"
#include "Protocol/PacketFraming.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace readysteam::social {

struct GameInviteRecord {
    std::string invite_id;
    uint64_t friend_steam_id{0};
    uint32_t app_id{0};
    rs_invite_kind_t kind{RS_INVITE_KIND_GAME};
    int64_t received_at_unix{0};
    uint64_t lobby_id{0};
    std::string connect_string;

    rs_game_invite_t to_c_struct() const noexcept;
};

struct PrepareJoinResult {
    rs_error_t error{RS_OK};
    rs_result_info_t result_info{};
    GameInviteRecord invite;
    std::vector<std::string> launch_arguments;
    bool requires_explicit_launch{true};
    bool delivered_to_running_game{false};
};

struct InviteActionResult {
    rs_error_t error{RS_OK};
    rs_result_info_t result_info{};
    bool request_sent{false};
    bool server_acknowledged{false};
    bool recipient_accepted{false};
};

class GameInvites final {
public:
    using FriendCheckFn = std::function<bool(uint64_t steam_id)>;
    using ClockFn = std::function<int64_t()>;

    static constexpr int64_t kInviteTtlSeconds = 600;
    static constexpr size_t kMaxInvites = 50;
    static constexpr size_t kMaxConnectBytes = 1024;

    explicit GameInvites(const core::Logger* logger = nullptr, ClockFn clock = {}) noexcept;

    void reset();

    // Pure validation & sanitization helpers (testable offline)
    static bool is_valid_lobby_steam_id(uint64_t steam_id) noexcept;
    static bool is_valid_wire_connect_string(std::string_view connect) noexcept;
    static bool extract_launch_arguments(
        const GameInviteRecord& invite,
        std::vector<std::string>& out_args);

    // Packet handling (returns true if a new unique valid invite was stored)
    bool on_packet(
        uint64_t self_steam_id,
        const protocol::DecodedPacket& pkt,
        const FriendCheckFn& is_friend,
        GameInviteRecord& out_invite);

    // Direct store helper (useful for tests & internal dispatch)
    bool store_invite(GameInviteRecord invite, GameInviteRecord* out_stored = nullptr);

    std::vector<GameInviteRecord> snapshot();
    std::optional<GameInviteRecord> find_invite(std::string_view invite_id);

    PrepareJoinResult prepare_join(std::string_view invite_id);
    InviteActionResult dismiss_invite(std::string_view invite_id);

    InviteActionResult send_game_invite(
        networking::SteamCMClient& cm_client,
        uint64_t self_steam_id,
        uint64_t peer_steam_id,
        uint32_t app_id,
        std::string_view connect_string,
        bool is_friend,
        bool is_playing_this_app) const;

private:
    void prune_locked(int64_t now_unix);
    int64_t now_unix() const;

    const core::Logger* logger_{nullptr};
    ClockFn clock_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, GameInviteRecord> invites_;
};

} // namespace readysteam::social
