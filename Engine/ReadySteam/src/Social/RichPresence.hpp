// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Networking/SteamCMClient.hpp"
#include "Protocol/PacketFraming.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace readysteam::social {

struct RichPresenceEntry {
    uint64_t friend_steam_id{0};
    uint32_t app_id{0};
    std::vector<std::pair<std::string, std::string>> kvs;

    std::optional<std::string> find_value(std::string_view key) const;
    std::optional<std::string> connect_string() const;
};

struct RichPresenceRequestResult {
    rs_error_t error{RS_OK};
    rs_result_info_t result_info{};
    bool request_sent{false};
    bool response_pending{false};
};

struct GameJoinStateResult {
    rs_error_t error{RS_OK};
    rs_result_info_t result_info{};
    rs_game_join_state_t state{RS_STRUCT_HEADER_INIT(rs_game_join_state_t), 0, false, false, {0, 0}};
};

class RichPresence final {
public:
    using FriendCheckFn = std::function<bool(uint64_t steam_id)>;

    static constexpr size_t kMaxCacheEntries = 512;
    static constexpr size_t kMaxPacketItems = 100;
    static constexpr size_t kMaxKvsPerItem = 30;
    static constexpr size_t kMaxKeyBytes = 64;
    static constexpr size_t kMaxValueBytes = 1024;

    explicit RichPresence(const core::Logger* logger = nullptr) noexcept : logger_(logger) {}

    void reset();
    void invalidate_self(uint64_t self_steam_id);

    // Pure validation helpers
    static bool is_valid_kv_key(std::string_view key) noexcept;
    static bool is_valid_kv_value(std::string_view value) noexcept;
    static bool valid_join_connect(std::string_view connect) noexcept;

    // Packet parsing & cache update
    // Returns entries accepted from EMsg::ClientRichPresenceInfo
    std::vector<RichPresenceEntry> on_packet(
        uint64_t self_steam_id,
        const protocol::DecodedPacket& pkt,
        const FriendCheckFn& is_friend);

    // Cache lookup
    std::optional<RichPresenceEntry> get_entry(uint32_t app_id, uint64_t steam_id) const;
    std::optional<std::string> get_connect_string(uint32_t app_id, uint64_t steam_id) const;
    std::vector<RichPresenceEntry> entries_for_friend(uint64_t steam_id) const;
    size_t cache_size() const;

    // Outbound requests
    RichPresenceRequestResult request_rich_presence(
        networking::SteamCMClient& cm_client,
        uint64_t self_steam_id,
        uint64_t peer_steam_id,
        uint32_t peer_game_app_id,
        bool is_friend) const;

    GameJoinStateResult get_game_join_state(
        networking::SteamCMClient* cm_client,
        uint64_t self_steam_id,
        uint32_t app_id,
        bool is_playing_this_app) const;

private:
    struct CacheKey {
        uint32_t app_id{0};
        uint64_t steam_id{0};
        bool operator==(const CacheKey& o) const noexcept {
            return app_id == o.app_id && steam_id == o.steam_id;
        }
    };
    struct CacheKeyHash {
        size_t operator()(const CacheKey& k) const noexcept {
            return (static_cast<size_t>(k.app_id) * 1099511628211ULL) ^
                   std::hash<uint64_t>{}(k.steam_id);
        }
    };

    const core::Logger* logger_{nullptr};
    mutable std::mutex mutex_;
    std::unordered_map<CacheKey, RichPresenceEntry, CacheKeyHash> cache_;
    std::deque<CacheKey> insertion_order_;
};

} // namespace readysteam::social
