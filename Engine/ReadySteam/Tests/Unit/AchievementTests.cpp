// SPDX-License-Identifier: GPL-3.0-only
#include <doctest/doctest.h>

#include "Achievements/AchievementService.hpp"
#include "Networking/SteamCMClient.hpp"

#include "steammessages_player.steamclient.pb.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

using namespace readysteam;
using namespace readysteam::achievements;

namespace {

std::vector<uint8_t> serialize_msg(const google::protobuf::MessageLite& msg) {
    std::vector<uint8_t> out(msg.ByteSizeLong());
    if (!out.empty()) {
        msg.SerializeToArray(out.data(), static_cast<int>(out.size()));
    }
    return out;
}

} // namespace

TEST_CASE("AchievementService sparse projection, hidden redaction, progress, and icon sanitization") {
    CPlayer_GetGameAchievements_Response schema;
    schema.set_schema_hash(0x12345678u);
    schema.set_schema_version(3);

    // 1. Unlocked normal achievement (relative filename icon)
    auto* a1 = schema.add_achievements();
    a1->set_internal_key(1);
    a1->set_internal_name("ACH_FIRST_WIN");
    a1->set_localized_name("First Victory");
    a1->set_localized_desc("Win one match.");
    a1->set_icon("abc123.jpg");
    a1->set_icon_gray("abc123_gray.jpg");
    a1->set_hidden(false);

    // 2. Hidden locked achievement (omitted from sparse user state!)
    auto* a2 = schema.add_achievements();
    a2->set_internal_key(2);
    a2->set_internal_name("ACH_SECRET_LOCKED");
    a2->set_localized_name("Secret Boss");
    a2->set_localized_desc("Defeat the hidden boss in chapter 9.");
    a2->set_icon("secret_open.png");
    a2->set_icon_gray("secret_locked.png");
    a2->set_hidden(true);

    // 3. Hidden UNLOCKED achievement (must NOT be redacted)
    auto* a3 = schema.add_achievements();
    a3->set_internal_key(3);
    a3->set_internal_name("ACH_SECRET_UNLOCKED");
    a3->set_localized_name("Found the Cave");
    a3->set_localized_desc("Discovered the hidden cave.");
    a3->set_icon("https://cdn.akamai.steamstatic.com/steamcommunity/public/images/apps/440/cave.jpg");
    a3->set_icon_gray("cave_gray.jpg");
    a3->set_hidden(true);

    // 4. Int-progress locked achievement
    auto* a4 = schema.add_achievements();
    a4->set_internal_key(4);
    a4->set_internal_name("ACH_COLLECTOR");
    a4->set_localized_name("Collector");
    a4->set_localized_desc("Collect 100 coins.");
    a4->set_progress_type(k_EAchievementProgressType_Int);
    a4->set_min_progress_int(0);
    a4->set_max_progress_int(100);
    a4->set_icon("http://evil.example.com/icon.jpg"); // rejected non-HTTPS
    a4->set_icon_gray("coins_gray.png");

    // 5. Archived achievement (excluded from total/items)
    auto* a5 = schema.add_achievements();
    a5->set_internal_key(5);
    a5->set_internal_name("ACH_ARCHIVED");
    a5->set_archived(true);

    CPlayer_GetUserAchievements_Response user;
    user.set_schema_hash(0x12345678u);
    user.set_schema_version(3);

    auto* u1 = user.add_achievements();
    u1->set_internal_key(1);
    u1->set_unlocked(true);
    u1->set_unlock_time(1700000100);

    auto* u3 = user.add_achievements();
    u3->set_internal_key(3);
    u3->set_unlocked(true);
    u3->set_unlock_time(1700000200);

    auto* u4 = user.add_achievements();
    u4->set_internal_key(4);
    u4->set_unlocked(false);
    u4->set_progress_int(42);

    const auto schema_bytes = serialize_msg(schema);
    const auto user_bytes = serialize_msg(user);
    const auto page = AchievementService::parse_and_project(
        440, "Italian", schema_bytes, user_bytes, 0, 100);

    REQUIRE(page.error == RS_OK);
    CHECK(page.app_id == 440);
    CHECK(page.language == "italian");
    CHECK(page.total == 4);
    CHECK(page.unlocked == 2);
    CHECK_FALSE(page.has_more);
    CHECK(page.schema_matches_state);
    CHECK(page.personal_state_complete);
    CHECK(page.read_only);
    REQUIRE(page.achievements.size() == 4);

    // 1. Unlocked normal
    CHECK(page.achievements[0].unlocked);
    CHECK(page.achievements[0].name == "First Victory");
    CHECK(page.achievements[0].description == "Win one match.");
    CHECK(page.achievements[0].icon_url ==
          "https://shared.akamai.steamstatic.com/community_assets/images/apps/440/abc123.jpg");
    CHECK(page.achievements[0].progress == doctest::Approx(1.0));
    CHECK(page.achievements[0].has_unlocked_at);
    CHECK(page.achievements[0].unlocked_at_unix == 1700000100);

    // 2. Hidden locked -> redacted description & icon URLs
    CHECK_FALSE(page.achievements[1].unlocked);
    CHECK(page.achievements[1].hidden);
    CHECK(page.achievements[1].state_known);
    CHECK(page.achievements[1].name == "Obiettivo nascosto");
    CHECK(page.achievements[1].description.empty());
    CHECK(page.achievements[1].icon_url.empty());
    CHECK(page.achievements[1].locked_icon_url.empty());

    // 3. Hidden unlocked -> full details revealed
    CHECK(page.achievements[2].unlocked);
    CHECK(page.achievements[2].name == "Found the Cave");
    CHECK(page.achievements[2].description == "Discovered the hidden cave.");
    CHECK(page.achievements[2].icon_url ==
          "https://cdn.akamai.steamstatic.com/steamcommunity/public/images/apps/440/cave.jpg");

    // 4. Progress & gray icon
    CHECK_FALSE(page.achievements[3].unlocked);
    CHECK(page.achievements[3].has_progress);
    CHECK(page.achievements[3].progress == doctest::Approx(0.42));
    CHECK(page.achievements[3].icon_url ==
          "https://shared.akamai.steamstatic.com/community_assets/images/apps/440/coins_gray.png");
}

TEST_CASE("AchievementService schema mismatch, 20,000 cap, duplicate key rejection, and retry") {
    CPlayer_GetGameAchievements_Response schema;
    schema.set_schema_hash(100);
    auto* a = schema.add_achievements();
    a->set_internal_key(1);
    a->set_internal_name("A1");

    CPlayer_GetUserAchievements_Response user;
    user.set_schema_hash(200);

    const auto mismatch = AchievementService::project_achievements(440, "english", schema, user);
    CHECK(mismatch.error == RS_ERR_ACHIEVEMENT_SCHEMA_CHANGED);

    // Version fallback mismatch when hashes are absent
    CPlayer_GetGameAchievements_Response ver_schema;
    ver_schema.set_schema_version(1);
    CPlayer_GetUserAchievements_Response ver_user;
    ver_user.set_schema_version(2);
    CHECK(AchievementService::project_achievements(440, "english", ver_schema, ver_user).error ==
          RS_ERR_ACHIEVEMENT_SCHEMA_CHANGED);

    // Duplicate key rejected
    auto* dup = schema.add_achievements();
    dup->set_internal_key(1);
    dup->set_internal_name("A1_DUP");
    user.set_schema_hash(100);
    CHECK(AchievementService::project_achievements(440, "english", schema, user).error == RS_ERR_PROTOCOL);

    // 20,000 cap enforced (20,001 rejected)
    CPlayer_GetGameAchievements_Response huge_schema;
    huge_schema.set_schema_hash(1);
    for (uint32_t i = 1; i <= RS_MAX_ACHIEVEMENTS_ITEMS + 1; ++i) {
        auto* item = huge_schema.add_achievements();
        item->set_internal_key(i);
        item->set_internal_name("ACH_" + std::to_string(i));
    }
    CPlayer_GetUserAchievements_Response huge_user;
    huge_user.set_schema_hash(1);
    const auto cap_res = AchievementService::project_achievements(440, "english", huge_schema, huge_user);
    CHECK(cap_res.error == RS_ERR_PROTOCOL);
    CHECK(std::string(cap_res.result_info.detail_code) == "achievement_schema_too_large");

    // Live fetch retries once when first attempt hits schema mismatch
    networking::SteamCMClient cm;
    AchievementService service;
    std::atomic<bool> cancel{false};
    int schema_calls = 0;
    int user_calls = 0;

    auto retry_rpc = [&](std::string_view method, std::span<const uint8_t>, protocol::JobRegistry::Callback cb, std::chrono::milliseconds) -> uint64_t {
        protocol::JobResult jr;
        jr.status = protocol::JobStatus::Completed;
        jr.packet.is_proto = true;
        jr.packet.proto_header.set_eresult(1);
        if (method == "Player.GetGameAchievements#1") {
            ++schema_calls;
            CPlayer_GetGameAchievements_Response s;
            s.set_schema_hash(schema_calls == 1 ? 10u : 20u);
            auto* it = s.add_achievements();
            it->set_internal_key(1);
            it->set_internal_name("ACH_RETRY");
            it->set_localized_name("Retry OK");
            jr.packet.body = serialize_msg(s);
        } else if (method == "Player.GetUserAchievements#1") {
            ++user_calls;
            CPlayer_GetUserAchievements_Response u;
            u.set_schema_hash(20u);
            jr.packet.body = serialize_msg(u);
        }
        cb(std::move(jr));
        return static_cast<uint64_t>(schema_calls + user_calls);
    };

    const auto fetched = service.fetch_achievements(
        cm, 76561198000000001ULL, 440, 0, 50, true, "english", cancel,
        std::chrono::seconds(5), retry_rpc);
    CHECK(fetched.error == RS_OK);
    CHECK(schema_calls == 2);
    CHECK(user_calls == 2);
    CHECK(fetched.schema_hash == 20u);

    bool current = true;
    const auto switched_rpc = [&](std::string_view method, std::span<const uint8_t> request,
                                  protocol::JobRegistry::Callback reply, std::chrono::milliseconds timeout) {
        current = false;
        return retry_rpc(method, request, std::move(reply), timeout);
    };
    const auto old_session = service.fetch_achievements(
        cm, 76561198000000001ULL, 440, 0, 50, true, "english", cancel,
        std::chrono::seconds(5), switched_rpc, [&] { return current; });
    CHECK(old_session.error == RS_ERR_DISCONNECTED);
    CHECK(schema_calls == 3);
    CHECK(user_calls == 2);
    CHECK(old_session.achievements.empty());
}

TEST_CASE("AchievementService icon URL sanitization rejects untrusted or malformed values") {
    CHECK(AchievementService::sanitize_icon_url(440, "icon_1.png") ==
          "https://shared.akamai.steamstatic.com/community_assets/images/apps/440/icon_1.png");
    CHECK(AchievementService::sanitize_icon_url(440, "https://shared.akamai.steamstatic.com/a/b.jpg") ==
          "https://shared.akamai.steamstatic.com/a/b.jpg");
    CHECK(AchievementService::sanitize_icon_url(440, "../secret.png").empty());
    CHECK(AchievementService::sanitize_icon_url(440, "icon.svg").empty());
    CHECK(AchievementService::sanitize_icon_url(440, "http://cdn.akamai.steamstatic.com/a.jpg").empty());
    CHECK(AchievementService::sanitize_icon_url(440, "https://user@steamstatic.com/a.jpg").empty());
    CHECK(AchievementService::sanitize_icon_url(440, "https://evil.example.org/a.jpg").empty());
    CHECK(AchievementService::sanitize_icon_url(440, "https://steamstatic.com:8443/a.jpg").empty());
}
