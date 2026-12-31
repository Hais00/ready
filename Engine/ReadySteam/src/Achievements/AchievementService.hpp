// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Networking/SteamCMClient.hpp"
#include "Protocol/JobRegistry.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include "steammessages_player.steamclient.pb.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace readysteam::achievements {

struct AchievementItemModel {
    uint32_t key{0};
    uint32_t unlocked_at_unix{0};
    double progress{0.0};
    bool hidden{false};
    bool state_known{true};
    bool unlocked{false};
    bool has_unlocked_at{false};
    bool has_progress{false};
    std::string internal_name;
    std::string name;
    std::string description;
    std::string icon_url;
    std::string locked_icon_url;
};

struct AchievementsPageResult {
    rs_error_t error{RS_OK};
    rs_result_info_t result_info{};
    uint32_t app_id{0};
    uint32_t schema_hash{0};
    uint32_t schema_version{0};
    uint32_t total{0};
    uint32_t unlocked{0};
    uint32_t offset{0};
    bool has_more{false};
    bool schema_matches_state{false};
    bool personal_state_complete{false};
    bool read_only{true};
    std::string language{"english"};
    std::vector<AchievementItemModel> achievements;
};

class AchievementService final {
public:
    using RpcSender = std::function<uint64_t(
        std::string_view method_name,
        std::span<const uint8_t> request_bytes,
        protocol::JobRegistry::Callback callback,
        std::chrono::milliseconds timeout)>;

    using SessionCheck = std::function<bool()>;

    static constexpr uint32_t kDefaultLimit = 100;
    static constexpr uint32_t kMaxLimit = 200;
    static constexpr size_t kMaxCacheEntries = 32;
    static constexpr std::chrono::seconds kCacheTtl{15};

    explicit AchievementService(const core::Logger* logger = nullptr) noexcept : logger_(logger) {}

    void reset();

    // Pure helpers & parser/projection functions (testable offline)
    static std::string sanitize_language(std::string_view language);
    static std::string sanitize_icon_url(uint32_t app_id, std::string_view value);

    static rs_error_t validate_schema_and_state(
        const ::CPlayer_GetGameAchievements_Response& schema,
        const ::CPlayer_GetUserAchievements_Response& user,
        std::string& out_detail_code) noexcept;

    static AchievementsPageResult project_achievements(
        uint32_t app_id,
        std::string_view language,
        const ::CPlayer_GetGameAchievements_Response& schema,
        const ::CPlayer_GetUserAchievements_Response& user,
        uint32_t offset = 0,
        uint32_t limit = kDefaultLimit);

    static AchievementsPageResult parse_and_project(
        uint32_t app_id,
        std::string_view language,
        std::span<const uint8_t> schema_proto_bytes,
        std::span<const uint8_t> user_proto_bytes,
        uint32_t offset = 0,
        uint32_t limit = kDefaultLimit);

    // Live RPCs with 15s TTL cache and single retry on schema change
    AchievementsPageResult fetch_achievements(
        networking::SteamCMClient& cm_client,
        uint64_t self_steam_id,
        uint32_t app_id,
        uint32_t offset,
        uint32_t limit,
        bool refresh,
        std::string_view language,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15),
        const RpcSender& custom_rpc = {},
        const SessionCheck& session_is_current = {});

private:
    struct CacheEntry {
        uint64_t self_steam_id{0};
        uint32_t app_id{0};
        std::string language;
        std::chrono::steady_clock::time_point created;
        ::CPlayer_GetGameAchievements_Response schema;
        ::CPlayer_GetUserAchievements_Response user;
    };

    const core::Logger* logger_{nullptr};
    mutable std::mutex mutex_;
    std::unordered_map<std::string, CacheEntry> cache_;
};

} // namespace readysteam::achievements
