// SPDX-License-Identifier: GPL-3.0-only
#include <doctest/doctest.h>

#include "Core/Crypto.hpp"
#include "Core/StringUtils.hpp"
#include "Library/LibraryAggregator.hpp"
#include "Library/PICSCache.hpp"
#include "Library/PublicCatalogHTTP.hpp"
#include "Licensing/DepotKeys.hpp"
#include "Licensing/OwnershipTicket.hpp"
#include "Licensing/PackageEntitlements.hpp"

#include "steammessages_clientserver.pb.h"
#include "steammessages_clientserver_2.pb.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

std::filesystem::path fixtures_pics_dir() {
    return std::filesystem::path(__FILE__).parent_path().parent_path() / "Fixtures" / "pics";
}

std::string read_text_file(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    REQUIRE(ifs.is_open());
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

readysteam::protocol::KeyValue parse_vdf_fixture(const std::string& filename) {
    const std::string text = read_text_file(fixtures_pics_dir() / filename);
    readysteam::protocol::KeyValue kv;
    REQUIRE(readysteam::protocol::KeyValue::parse_text(text, kv));
    return kv;
}

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(const std::string& prefix) {
        const auto unique = std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count());
        path = std::filesystem::temp_directory_path() / (prefix + "_" + unique);
        std::filesystem::create_directories(path);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

constexpr uint64_t kValidSteamId = 76561197960287930ULL; // Individual universe=1, type=1, instance=1

} // namespace

TEST_CASE("PICSCache atomic persistence, invalidation, corrupt recovery, and 20k bound") {
    using namespace readysteam::library;
    ScopedTempDir tmp("rs_pics_cache_test");

    {
        PICSCache cache(tmp.path);
        CHECK(cache.cache_root() == tmp.path / "SteamPICS");
        CHECK(cache.max_entries() == 20000);

        PICSAppRecord rec;
        rec.app_id = 440;
        rec.change_number = 12345;
        rec.missing_token = false;
        rec.kv = parse_vdf_fixture("app_440.vdf");

        REQUIRE(cache.put_app(rec));
        CHECK(std::filesystem::exists(cache.cache_root() / "app_440.pics"));

        // Verify no leftover temp files remain after atomic rename
        size_t tmp_count = 0;
        for (const auto& entry : std::filesystem::directory_iterator(cache.cache_root())) {
            if (entry.path().filename().string().rfind(".tmp_", 0) == 0) {
                ++tmp_count;
            }
        }
        CHECK(tmp_count == 0);
    }

    // No product data arrived. A default KeyValue is not the invalid sentinel.
    {
        PICSCache cache(tmp.path);
        PICSAppRecord empty;
        empty.app_id = 440;
        empty.change_number = 12346;
        REQUIRE_FALSE(cache.put_app(empty));
        REQUIRE(cache.get_app(440, 12345).has_value());
        CHECK(cache.get_app(440)->kv["common"]["name"].as_string() == "Team Fortress 2");
        empty.app_id = 441;
        REQUIRE_FALSE(cache.put_app(empty));
        CHECK_FALSE(cache.get_app(441).has_value());
    }

    // Reload from disk in fresh instance
    {
        PICSCache cache(tmp.path);
        auto loaded = cache.get_app(440, 12345);
        REQUIRE(loaded.has_value());
        CHECK(loaded->app_id == 440);
        CHECK(loaded->change_number == 12345);
        CHECK(loaded->kv["common"]["name"].as_string() == "Team Fortress 2");

        // change_number mismatch invalidates entry
        auto stale = cache.get_app(440, 99999);
        CHECK_FALSE(stale.has_value());
        CHECK_FALSE(std::filesystem::exists(cache.cache_root() / "app_440.pics"));
    }

    // Schema version mismatch invalidates entry gracefully
    {
        PICSCache cache_v1(tmp.path, 100, nullptr, 1);
        PICSPackageRecord pkg;
        pkg.package_id = 100;
        pkg.change_number = 55;
        pkg.kv = parse_vdf_fixture("pkg_100.vdf");
        REQUIRE(cache_v1.put_package(pkg));

        PICSCache cache_v2(tmp.path, 100, nullptr, 2);
        CHECK_FALSE(cache_v2.get_package(100).has_value());
    }

    // Corrupt file graceful fallback
    {
        PICSCache cache(tmp.path);
        PICSAppRecord rec;
        rec.app_id = 220;
        rec.change_number = 7;
        rec.kv = parse_vdf_fixture("app_shared_parent.vdf");
        REQUIRE(cache.put_app(rec));

        // Corrupt a fresh disk-only read by overwriting the file with garbage
        PICSCache cold_cache(tmp.path);
        const auto file_path = cold_cache.cache_root() / "app_220.pics";
        {
            std::ofstream ofs(file_path, std::ios::binary | std::ios::trunc);
            ofs << "CORRUPT_DATA_12345";
        }
        CHECK_FALSE(cold_cache.get_app(220).has_value());
        CHECK_FALSE(std::filesystem::exists(file_path));
    }

    // Memory bound clamped <= 20000 and enforced via LRU eviction
    {
        PICSCache clamped(std::filesystem::path{}, 50000);
        CHECK(clamped.max_entries() == 20000);

        for (uint32_t i = 1; i <= 20005; ++i) {
            PICSAppRecord rec;
            rec.app_id = i;
            rec.change_number = 1;
            rec.kv.children.emplace_back("appid", std::to_string(i));
            CHECK(clamped.put_app(rec));
        }
        CHECK(clamped.memory_entry_count() == 20000);
        // Oldest entries (1..5) should have been evicted
        CHECK_FALSE(clamped.get_app(1).has_value());
        CHECK(clamped.get_app(20005).has_value());
    }
}

TEST_CASE("PublicCatalogHTTP parses appdetails JSON and enforces sanitization invariants") {
    using namespace readysteam::library;

    const std::string json = read_text_file(fixtures_pics_dir() / "appdetails_440.json");
    const auto res = PublicCatalogHTTP::parse_appdetails_json(440, json, false);
    REQUIRE(res.error == RS_OK);
    REQUIRE(res.details.has_value());

    const auto& d = *res.details;
    CHECK(d.app_id == 440);
    CHECK(d.title == "Team Fortress 2 & Classic");
    CHECK(d.short_description == "Nine distinct classes — tactical fun.");
    CHECK(d.description == "Nine distinct classes & arenas.");
    CHECK(d.supported_languages == "English*, French\nGerman*\n*languages with full audio support");
    CHECK(d.developers == std::vector<std::string>{"Valve"});
    CHECK(d.publishers == std::vector<std::string>{"Valve"});
    CHECK(d.genres == std::vector<std::string>{"Action", "Free To Play"});
    CHECK(d.categories == std::vector<std::string>{"Multi-player", "Co-op"});
    CHECK(d.release_date == "Oct 10, 2007");
    CHECK(d.platforms_mask == (RS_PLATFORM_MASK_WINDOWS | RS_PLATFORM_MASK_MACOS | RS_PLATFORM_MASK_LINUX));
    CHECK(d.content_type == "game");
    CHECK(d.library_kind == RS_LIBRARY_KIND_GAME);
    CHECK(d.is_free == true);
    CHECK(d.controller_support == "full");
    CHECK(d.achievements_count == 520);
    CHECK(d.windows_min_storage_bytes == 15000000000ULL);
    CHECK(d.macos_min_storage_bytes == 1610612736ULL); // 1.5 * 1073741824
    CHECK(d.banner_url == "https://shared.akamai.steamstatic.com/store_item_assets/steam/apps/440/header.jpg");
    CHECK(d.hero_url == "https://shared.akamai.steamstatic.com/store_item_assets/steam/apps/440/page_bg_raw.jpg");
    CHECK(d.capsule_url == "https://shared.akamai.steamstatic.com/store_item_assets/steam/apps/440/capsule_184x69.jpg");
    CHECK(d.metadata_complete);
    CHECK_FALSE(d.content_info_unavailable);
    CHECK_FALSE(d.description_unavailable);

    // Error & validation checks
    CHECK(PublicCatalogHTTP::parse_appdetails_json(440, R"({"440":{"success":false}})").error == RS_ERR_NOT_FOUND);
    CHECK(PublicCatalogHTTP::parse_appdetails_json(440, R"({"440":{"success":true,"data":{"steam_appid":570}}})").error == RS_ERR_PROTOCOL);
    CHECK(PublicCatalogHTTP::parse_appdetails_json(440, "{broken").error == RS_ERR_PROTOCOL);

    CHECK(PublicCatalogHTTP::validate_image_url("http://shared.akamai.steamstatic.com/a.jpg").empty());
    CHECK(PublicCatalogHTTP::validate_image_url("https://evil.example.com/a.jpg").empty());
    CHECK(PublicCatalogHTTP::validate_image_url("https://user@shared.akamai.steamstatic.com/a.jpg").empty());
    CHECK(PublicCatalogHTTP::validate_image_url("https://shared.akamai.steamstatic.com:443/a.jpg").empty());
    CHECK(PublicCatalogHTTP::validate_image_url("https://shared.akamai.steamstatic.com/a.jpg#frag").empty());

    CHECK(PublicCatalogHTTP::normalize_language("English") == std::optional<std::string>("english"));
    CHECK(PublicCatalogHTTP::normalize_language("zh_CN") == std::optional<std::string>("zh_cn"));
    CHECK_FALSE(PublicCatalogHTTP::normalize_language("").has_value());
    CHECK_FALSE(PublicCatalogHTTP::normalize_language("en?bad=1").has_value());
}

TEST_CASE("PackageEntitlements resolves packages, extended flags, and shared depotfromapp bounds") {
    using namespace readysteam::licensing;
    using namespace readysteam::library;

    PICSPackageRecord pkg;
    pkg.package_id = 100;
    pkg.change_number = 10;
    pkg.kv = parse_vdf_fixture("pkg_100.vdf");

    std::unordered_map<uint32_t, PICSPackageRecord> pkgs;
    pkgs.emplace(100, pkg);

    const auto ent = PackageEntitlements::resolve_package_entitlements({100, 100}, pkgs);
    REQUIRE(ent.error == RS_OK);
    CHECK(ent.app_ids == std::unordered_set<uint32_t>{440, 220});
    CHECK(ent.depot_ids == std::unordered_set<uint32_t>{441, 443, 228981});
    CHECK(ent.entitled_ids == std::unordered_set<uint32_t>{440, 220, 441, 443, 228981});
    REQUIRE(ent.extended.count(100) == 1);
    CHECK(ent.extended.at(100).exclude_from_sharing == true);
    CHECK(ent.extended.at(100).allow_cross_region_trading == true);
    CHECK(ent.extended.at(100).free_weekend == false);
    CHECK(ent.extended.at(100).territory_code == "US");

    // Missing package
    const auto missing = PackageEntitlements::resolve_package_entitlements({100, 999}, pkgs);
    CHECK(missing.error == RS_ERR_NOT_FOUND);
    CHECK(missing.reason == "ownership_package_missing");

    // Invalid ID inside package
    PICSPackageRecord bad_pkg;
    bad_pkg.package_id = 101;
    REQUIRE(readysteam::protocol::KeyValue::parse_text(
        R"("101" { "appids" { "0" "not_a_number" } })", bad_pkg.kv));
    std::unordered_map<uint32_t, PICSPackageRecord> bad_pkgs{{101, bad_pkg}};
    const auto bad_ent = PackageEntitlements::resolve_package_entitlements({101}, bad_pkgs);
    CHECK(bad_ent.error == RS_ERR_PROTOCOL);
    CHECK(bad_ent.reason == "ownership_package_invalid_id");

    // Shared depotfromapp depth-8 limit
    {
        auto make_chain_app = [](uint32_t id, uint32_t parent) {
            PICSAppRecord r;
            r.app_id = id;
            std::string vdf = "\"appinfo\" { \"depots\" { \"10\" { ";
            if (parent != 0) {
                vdf += "\"depotfromapp\" \"" + std::to_string(parent) + "\" ";
            } else {
                vdf += "\"manifests\" { \"public\" { \"gid\" \"1\" \"size\" \"10\" \"download\" \"5\" } } ";
            }
            vdf += "} } }";
            REQUIRE(readysteam::protocol::KeyValue::parse_text(vdf, r.kv));
            return r;
        };

        std::unordered_map<uint32_t, PICSAppRecord> store;
        for (uint32_t id = 1; id <= 11; ++id) {
            store.emplace(id, make_chain_app(id, id < 11 ? id + 1 : 0));
        }

        size_t rounds = 0;
        std::atomic<bool> cancel{false};
        std::unordered_map<uint32_t, PICSAppRecord> resolved;
        const bool ok = PackageEntitlements::resolve_with_shared_apps(
            {1},
            [&](const std::vector<uint32_t>& ids,
                std::unordered_map<uint32_t, PICSAppRecord>& out,
                std::atomic<bool>&) {
                ++rounds;
                for (uint32_t id : ids) {
                    out.emplace(id, store.at(id));
                }
                return true;
            },
            resolved,
            cancel);
        CHECK(ok);
        // 1 initial round + 8 parent depth rounds = 9 rounds (stops at depth 8 -> apps 1..9)
        CHECK(rounds == 9);
        CHECK(resolved.size() == 9);
        CHECK(resolved.count(9) == 1);
        CHECK(resolved.count(10) == 0);
    }

    // 512-parent guard
    {
        PICSAppRecord root;
        root.app_id = 1;
        std::string vdf = "\"appinfo\" { \"depots\" { ";
        for (uint32_t i = 100; i < 620; ++i) {
            vdf += "\"" + std::to_string(i) + "\" { \"depotfromapp\" \"" + std::to_string(i) + "\" } ";
        }
        vdf += "} }";
        REQUIRE(readysteam::protocol::KeyValue::parse_text(vdf, root.kv));

        std::atomic<bool> cancel{false};
        std::unordered_map<uint32_t, PICSAppRecord> resolved;
        bool fetched_parents = false;
        const bool ok = PackageEntitlements::resolve_with_shared_apps(
            {1},
            [&](const std::vector<uint32_t>& ids,
                std::unordered_map<uint32_t, PICSAppRecord>& out,
                std::atomic<bool>&) {
                if (ids.size() == 1 && ids[0] == 1) {
                    out.emplace(1, root);
                    return true;
                }
                fetched_parents = true;
                return true;
            },
            resolved,
            cancel);
        CHECK(ok);
        CHECK_FALSE(fetched_parents);
        CHECK(resolved.size() == 1);
    }
}

TEST_CASE("OwnershipTicket evaluates protobuf response and immediately zeroizes ticket bytes") {
    using namespace readysteam::licensing;

    const std::string raw_ticket = "SECRET_OWNERSHIP_TICKET_PAYLOAD_BYTES_123456";
    std::array<uint8_t, 32> expected_digest{};
    REQUIRE(readysteam::core::sha256(
        std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(raw_ticket.data()), raw_ticket.size()),
        expected_digest));
    const std::string expected_hex = readysteam::core::hex_encode(expected_digest, false);

    // Direct zeroization test on mutable buffer
    std::vector<uint8_t> mutable_ticket(raw_ticket.begin(), raw_ticket.end());
    const auto direct_eval = OwnershipTicket::evaluate_and_zeroize(
        440,
        kValidSteamId,
        static_cast<uint32_t>(readysteam::core::EResult::OK),
        440,
        std::span<uint8_t>(mutable_ticket));
    CHECK(direct_eval.authorized);
    CHECK(direct_eval.error == RS_OK);
    CHECK(direct_eval.ticket_sha256 == expected_hex);
    for (uint8_t b : mutable_ticket) {
        CHECK(b == 0);
    }

    // Protobuf response parsing (valid)
    {
        CMsgClientGetAppOwnershipTicketResponse resp;
        resp.set_eresult(static_cast<uint32_t>(readysteam::core::EResult::OK));
        resp.set_app_id(440);
        resp.set_ticket(raw_ticket);
        std::vector<uint8_t> body(resp.ByteSizeLong());
        REQUIRE(resp.SerializeToArray(body.data(), static_cast<int>(body.size())));

        const auto eval = OwnershipTicket::parse_and_evaluate_ticket_response(
            440, kValidSteamId, body);
        CHECK(eval.authorized);
        CHECK(eval.ownership_ticket_received);
        CHECK(eval.app_matched);
        CHECK(eval.steam_id_present);
        CHECK(eval.ticket_sha256 == expected_hex);
        CHECK(eval.stage == "authorized");
    }

    // Denied EResult
    {
        CMsgClientGetAppOwnershipTicketResponse resp;
        resp.set_eresult(static_cast<uint32_t>(readysteam::core::EResult::AccessDenied));
        resp.set_app_id(440);
        resp.set_ticket(raw_ticket);
        std::vector<uint8_t> body(resp.ByteSizeLong());
        REQUIRE(resp.SerializeToArray(body.data(), static_cast<int>(body.size())));

        const auto eval = OwnershipTicket::parse_and_evaluate_ticket_response(
            440, kValidSteamId, body);
        CHECK_FALSE(eval.authorized);
        CHECK(eval.error == RS_ERR_NOT_AUTHORIZED);
    }

    // App mismatch / empty ticket / invalid SteamID
    {
        CMsgClientGetAppOwnershipTicketResponse resp;
        resp.set_eresult(static_cast<uint32_t>(readysteam::core::EResult::OK));
        resp.set_app_id(570);
        resp.set_ticket(raw_ticket);
        std::vector<uint8_t> body(resp.ByteSizeLong());
        REQUIRE(resp.SerializeToArray(body.data(), static_cast<int>(body.size())));

        CHECK_FALSE(OwnershipTicket::parse_and_evaluate_ticket_response(440, kValidSteamId, body).authorized);

        resp.set_app_id(440);
        resp.clear_ticket();
        body.resize(resp.ByteSizeLong());
        REQUIRE(resp.SerializeToArray(body.data(), static_cast<int>(body.size())));
        CHECK_FALSE(OwnershipTicket::parse_and_evaluate_ticket_response(440, kValidSteamId, body).authorized);

        resp.set_ticket(raw_ticket);
        body.resize(resp.ByteSizeLong());
        REQUIRE(resp.SerializeToArray(body.data(), static_cast<int>(body.size())));
        CHECK_FALSE(OwnershipTicket::parse_and_evaluate_ticket_response(440, 0ULL, body).authorized);
    }
}

TEST_CASE("DepotKeys parses decryption key into SecretBuffer and zeroizes cleanly") {
    using namespace readysteam::licensing;

    CMsgClientGetDepotDecryptionKeyResponse resp;
    resp.set_eresult(static_cast<int32_t>(readysteam::core::EResult::OK));
    resp.set_depot_id(441);
    const std::string key_bytes(32, '\xAB');
    resp.set_depot_encryption_key(key_bytes);

    std::vector<uint8_t> body(resp.ByteSizeLong());
    REQUIRE(resp.SerializeToArray(body.data(), static_cast<int>(body.size())));

    auto res = DepotKeys::parse_depot_key_response(441, body);
    CHECK(res.authorized);
    CHECK(res.error == RS_OK);
    CHECK(res.key.size() == 32);
    res.zeroize();
    CHECK(res.key.empty());

    // Depot ID mismatch
    CHECK_FALSE(DepotKeys::parse_depot_key_response(442, body).authorized);
}

TEST_CASE("LibraryAggregator integrates cache, packages, owned games, size overviews, and 20k bound") {
    using namespace readysteam::library;
    ScopedTempDir tmp("rs_lib_agg_test");
    PICSCache cache(tmp.path);

    // Pre-populate app 220 in cache so fetch_apps shouldn't be asked for it
    PICSAppRecord cached_220;
    cached_220.app_id = 220;
    cached_220.change_number = 1;
    cached_220.kv = parse_vdf_fixture("app_shared_parent.vdf");
    REQUIRE(cache.put_app(cached_220));

    PICSAppRecord app_440;
    app_440.app_id = 440;
    app_440.change_number = 2;
    app_440.kv = parse_vdf_fixture("app_440.vdf");

    std::vector<uint32_t> fetched_app_requests;
    auto fetch_owned = [](std::atomic<bool>&) {
        OwnedGamesSnapshot s;
        s.available = true;
        s.status = "available";
        OwnedGameEntry g;
        g.app_id = 440;
        g.name = "Team Fortress 2";
        g.playtime_minutes = 120;
        s.games.emplace(440, g);
        return s;
    };
    auto fetch_pkgs = [](
        std::unordered_set<uint32_t>& out_pkg_apps,
        std::unordered_set<uint32_t>& out_entitled,
        bool& out_complete,
        std::atomic<bool>&) {
        out_pkg_apps = {220, 440};
        out_entitled = {220, 440, 441, 443, 228981};
        out_complete = true;
        return true;
    };
    auto fetch_apps = [&](
        const std::vector<uint32_t>& ids,
        std::unordered_map<uint32_t, PICSAppRecord>& out,
        std::atomic<bool>&) {
        for (uint32_t id : ids) {
            fetched_app_requests.push_back(id);
            if (id == 440) {
                out.emplace(440, app_440);
            }
        }
        return true;
    };

    LibraryFetchOptions opts;
    opts.paged = false;
    std::vector<AggregatedLibraryPage> pages;
    auto task = LibraryAggregator::collect_async_with_providers(
        fetch_owned,
        fetch_pkgs,
        fetch_apps,
        &cache,
        opts,
        [&](const AggregatedLibraryPage& p) { pages.push_back(p); });

    const auto result = task->wait();
    REQUIRE(result.error == RS_OK);
    REQUIRE(pages.size() == 1);
    CHECK(pages[0].page.total_games == 2);
    REQUIRE(pages[0].page.games.size() == 2);
    REQUIRE(pages[0].size_overviews.size() == 2);
    // 220 was served from cache; only 440 was fetched
    CHECK(fetched_app_requests == std::vector<uint32_t>{440});
    CHECK(cache.get_app(440).has_value());
    // App 440 macOS overview is available directly from app_440.vdf
    CHECK(pages[0].size_overviews[1].macos.available);
    CHECK(pages[0].size_overviews[1].macos.installed_bytes == 3072000000ULL);

    // 20,000-item bound check
    auto fetch_too_many = [](
        std::unordered_set<uint32_t>& out_pkg_apps,
        std::unordered_set<uint32_t>& out_entitled,
        bool& out_complete,
        std::atomic<bool>&) {
        for (uint32_t i = 1; i <= 20001; ++i) {
            out_pkg_apps.insert(i);
            out_entitled.insert(i);
        }
        out_complete = true;
        return true;
    };
    std::atomic<bool> cancel{false};
    const auto too_large_res = LibraryAggregator::collect_with_providers(
        [](std::atomic<bool>&) { return OwnedGamesSnapshot{}; },
        fetch_too_many,
        fetch_apps,
        nullptr,
        opts,
        {},
        cancel);
    CHECK(too_large_res.error == RS_ERR_PROTOCOL);
    CHECK(too_large_res.detail_code == "library_too_large");
}
