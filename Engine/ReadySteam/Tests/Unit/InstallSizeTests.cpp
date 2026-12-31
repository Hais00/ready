// SPDX-License-Identifier: GPL-3.0-only
#include <doctest/doctest.h>

#include "ContentProvider/DepotSelector.hpp"
#include "ContentProvider/InstallSizePlanner.hpp"
#include "Protocol/KeyValue.hpp"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace {

std::filesystem::path fixtures_pics_dir() {
    return std::filesystem::path(__FILE__).parent_path().parent_path() / "Fixtures" / "pics";
}

readysteam::library::PICSAppRecord load_app_fixture(uint32_t app_id, const std::string& filename) {
    std::ifstream ifs(fixtures_pics_dir() / filename, std::ios::binary);
    REQUIRE(ifs.is_open());
    const std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    readysteam::library::PICSAppRecord rec;
    rec.app_id = app_id;
    rec.change_number = 1;
    REQUIRE(readysteam::protocol::KeyValue::parse_text(text, rec.kv));
    return rec;
}

} // namespace

TEST_CASE("DepotSelector matches SteamInstallSizes and steam_install_plan.py SHA-256 fingerprint") {
    using namespace readysteam::content;
    using namespace readysteam::library;

    std::unordered_map<uint32_t, PICSAppRecord> apps;
    apps.emplace(440, load_app_fixture(440, "app_440.vdf"));
    apps.emplace(220, load_app_fixture(220, "app_shared_parent.vdf"));

    // Windows 64-bit public english (READY_DOWNLOAD_V1 parity)
    {
        InstallPlanRequest req;
        req.app_id = 440;
        req.platform = RS_PLATFORM_WINDOWS;
        req.branch = "public";
        req.language = "english";
        req.architecture = "64";

        const auto plan = DepotSelector::select(req, apps);
        REQUIRE(plan.available);
        CHECK(plan.status == "available");
        CHECK(plan.reason == "account_selection_unverified");
        CHECK_FALSE(plan.verified);
        CHECK(plan.launch_metadata_available);
        REQUIRE(plan.launch_entries.size() == 2);
        CHECK(plan.launch_entries[0].executable == "tf_win64.exe");
        CHECK(plan.launch_entries[0].os_list == "windows");
        CHECK(plan.launch_entries[1].executable == "tf.sh");
        CHECK(plan.launch_entries[1].os_list == "macos");

        // Selected depots: 441 (from 440) and 228981 (shared from 220)
        // Excluded: 442 (32-bit), 443 (macos), 444 (german), 445 (lowviolence)
        REQUIRE(plan.depots.size() == 2);
        CHECK(plan.depots[0].depot_id == 441);
        CHECK(plan.depots[0].source_app_id == 440);
        CHECK(plan.depots[0].manifest_id == 111111111111111111ULL);
        CHECK(plan.depots[0].download_bytes == 1024000000ULL);
        CHECK(plan.depots[0].installed_bytes == 2048000000ULL);

        CHECK(plan.depots[1].depot_id == 228981);
        CHECK(plan.depots[1].source_app_id == 220);
        CHECK(plan.depots[1].manifest_id == 999999999999999999ULL);
        CHECK(plan.depots[1].download_bytes == 52428800ULL);
        CHECK(plan.depots[1].installed_bytes == 104857600ULL);

        CHECK(plan.download_bytes == 1076428800ULL);
        CHECK(plan.installed_bytes == 2152857600ULL);
        CHECK(plan.fingerprint_sha256 ==
              "5c794955b13165fc5b58a53b05c4c85747f15d719ad073b0edcde398ad3659f7");
    }

    // macOS 64-bit public english
    {
        InstallPlanRequest req;
        req.app_id = 440;
        req.platform = RS_PLATFORM_MACOS;

        const auto plan = DepotSelector::select(req, apps);
        REQUIRE(plan.available);
        REQUIRE(plan.depots.size() == 1);
        CHECK(plan.depots[0].depot_id == 443);
        CHECK(plan.download_bytes == 1536000000ULL);
        CHECK(plan.installed_bytes == 3072000000ULL);
        CHECK(plan.fingerprint_sha256 ==
              "dd99c503a76e21ee5c48a45805a5d4b101969f2ecc26c204db7c8893c17f6add");
    }

    // Strict READY_DOWNLOAD_V1 rejects non-public branch / non-english / non-64 arch
    {
        InstallPlanRequest bad_branch{440, RS_PLATFORM_WINDOWS, "beta", "english", "64", SelectionMode::ReadyDownloadV1};
        CHECK_FALSE(DepotSelector::select(bad_branch, apps).available);
        CHECK(DepotSelector::select(bad_branch, apps).reason == "branch_not_supported");

        InstallPlanRequest bad_lang{440, RS_PLATFORM_WINDOWS, "public", "german", "64", SelectionMode::ReadyDownloadV1};
        CHECK(DepotSelector::select(bad_lang, apps).reason == "language_not_supported");

        InstallPlanRequest bad_arch{440, RS_PLATFORM_WINDOWS, "public", "english", "32", SelectionMode::ReadyDownloadV1};
        CHECK(DepotSelector::select(bad_arch, apps).reason == "architecture_not_supported");
    }

    // Parameterized mode supports non-english language selection and deterministic fingerprint
    {
        InstallPlanRequest german_req{440, RS_PLATFORM_WINDOWS, "public", "german", "64", SelectionMode::Parameterized};
        const auto plan = DepotSelector::select(german_req, apps);
        REQUIRE(plan.available);
        REQUIRE(plan.depots.size() == 3); // 441 + 444 (german) + 228981
        CHECK(plan.depots[1].depot_id == 444);
        CHECK(plan.fingerprint_sha256.size() == 64);
    }
}

TEST_CASE("DepotSelector handles dlcappid, cycles, missing parents, invalid manifests, and limits") {
    using namespace readysteam::content;
    using namespace readysteam::library;

    // dlcappid handling
    {
        std::unordered_map<uint32_t, PICSAppRecord> apps;
        apps.emplace(500, load_app_fixture(500, "app_dlc.vdf"));

        InstallPlanRequest req{500, RS_PLATFORM_WINDOWS};
        const auto unknown = DepotSelector::select(req, apps, nullptr);
        CHECK_FALSE(unknown.available);
        CHECK(unknown.reason == "dlc_ownership_unknown");

        const std::unordered_set<uint32_t> base_only{501};
        const auto base_plan = DepotSelector::select(req, apps, &base_only);
        REQUIRE(base_plan.available);
        REQUIRE(base_plan.depots.size() == 1);
        CHECK(base_plan.depots[0].depot_id == 501);
        CHECK(base_plan.reason == "depot_access_check_required");

        const std::unordered_set<uint32_t> with_dlc{501, 502};
        const auto dlc_plan = DepotSelector::select(req, apps, &with_dlc);
        REQUIRE(dlc_plan.available);
        REQUIRE(dlc_plan.depots.size() == 2);
        CHECK(dlc_plan.installed_bytes == 3000000ULL);
    }

    // Shared depot cycle detection
    {
        PICSAppRecord a1, a2;
        a1.app_id = 10;
        a2.app_id = 11;
        REQUIRE(readysteam::protocol::KeyValue::parse_text(
            R"("appinfo" { "common" { "oslist" "windows" } "depots" { "99" { "depotfromapp" "11" } } })", a1.kv));
        REQUIRE(readysteam::protocol::KeyValue::parse_text(
            R"("appinfo" { "common" { "oslist" "windows" } "depots" { "99" { "depotfromapp" "10" } } })", a2.kv));
        std::unordered_map<uint32_t, PICSAppRecord> apps{{10, a1}, {11, a2}};
        const auto plan = DepotSelector::select({10, RS_PLATFORM_WINDOWS}, apps);
        CHECK_FALSE(plan.available);
        CHECK(plan.reason == "shared_depot_cycle");
    }

    // Missing shared depot parent
    {
        PICSAppRecord a1;
        a1.app_id = 10;
        REQUIRE(readysteam::protocol::KeyValue::parse_text(
            R"("appinfo" { "common" { "oslist" "windows" } "depots" { "99" { "depotfromapp" "999" } } })", a1.kv));
        std::unordered_map<uint32_t, PICSAppRecord> apps{{10, a1}};
        const auto plan = DepotSelector::select({10, RS_PLATFORM_WINDOWS}, apps);
        CHECK_FALSE(plan.available);
        CHECK(plan.reason == "shared_depot_metadata_missing");
    }

    // Invalid manifest gid (0 or UINT64_MAX) and size overflow
    {
        PICSAppRecord bad_gid;
        bad_gid.app_id = 20;
        REQUIRE(readysteam::protocol::KeyValue::parse_text(
            R"("appinfo" { "common" { "oslist" "windows" } "depots" { "21" { "manifests" { "public" { "gid" "0" "size" "10" "download" "5" } } } } })",
            bad_gid.kv));
        std::unordered_map<uint32_t, PICSAppRecord> apps{{20, bad_gid}};
        CHECK(DepotSelector::select({20, RS_PLATFORM_WINDOWS}, apps).reason == "manifest_size_unavailable");

        PICSAppRecord overflow_app;
        overflow_app.app_id = 21;
        const std::string max_u64 = std::to_string(std::numeric_limits<uint64_t>::max());
        REQUIRE(readysteam::protocol::KeyValue::parse_text(
            "\"appinfo\" { \"common\" { \"oslist\" \"windows\" } \"depots\" { "
            "\"31\" { \"manifests\" { \"public\" { \"gid\" \"1\" \"size\" \"" + max_u64 + "\" \"download\" \"1\" } } } "
            "\"32\" { \"manifests\" { \"public\" { \"gid\" \"2\" \"size\" \"1\" \"download\" \"1\" } } } "
            "} }",
            overflow_app.kv));
        apps[21] = overflow_app;
        CHECK(DepotSelector::select({21, RS_PLATFORM_WINDOWS}, apps).reason == "size_overflow");
    }

    // > 256 depots rejected
    {
        PICSAppRecord many;
        many.app_id = 30;
        std::string vdf = R"("appinfo" { "common" { "oslist" "windows" } "depots" { )";
        for (uint32_t i = 1; i <= 257; ++i) {
            vdf += "\"" + std::to_string(i) + R"(" { "manifests" { "public" { "gid" "1" "size" "1" "download" "1" } } } )";
        }
        vdf += "} }";
        REQUIRE(readysteam::protocol::KeyValue::parse_text(vdf, many.kv));
        std::unordered_map<uint32_t, PICSAppRecord> apps{{30, many}};
        CHECK(DepotSelector::select({30, RS_PLATFORM_WINDOWS}, apps).reason == "too_many_depots");
    }
}

TEST_CASE("InstallSizePlanner builds unverified overview and verified plan with DepotKeys verifier") {
    using namespace readysteam::content;
    using namespace readysteam::library;

    const auto app_440 = load_app_fixture(440, "app_440.vdf");
    const auto app_220 = load_app_fixture(220, "app_shared_parent.vdf");

    // Overview without shared parent: Windows fails shared_depot_metadata_missing, macOS succeeds unverified
    const auto ov = InstallSizePlanner::build_overview(440, &app_440.kv);
    CHECK_FALSE(ov.windows.available);
    CHECK(ov.windows.reason == "shared_depot_metadata_missing");
    CHECK(ov.macos.available);
    CHECK_FALSE(ov.macos.verified);
    CHECK(ov.macos.reason == "account_selection_unverified");

    // Verified plan with shared parent & mock key verification
    std::unordered_map<uint32_t, PICSAppRecord> apps{{440, app_440}, {220, app_220}};
    const std::unordered_set<uint32_t> entitled{441, 228981};
    std::atomic<bool> cancel{false};

    auto verify_ok = [](const std::vector<readysteam::licensing::DepotVerifyQuery>& depots,
                        std::atomic<bool>&,
                        rs_error_t&,
                        std::string&) {
        return depots.size() == 2 &&
               depots[0].depot_id == 441 && depots[0].source_app_id == 440 &&
               depots[1].depot_id == 228981 && depots[1].source_app_id == 220;
    };

    const auto verified_res = InstallSizePlanner::build_plan_with_verifier(
        {440, RS_PLATFORM_WINDOWS},
        apps,
        &entitled,
        true,
        verify_ok,
        cancel);
    REQUIRE(verified_res.error == RS_OK);
    REQUIRE(verified_res.plan.available);
    CHECK(verified_res.plan.verified);
    CHECK(verified_res.plan.has_required_bytes);
    CHECK(verified_res.plan.required_bytes == verified_res.plan.installed_bytes);

    // C ABI struct allocation & free
    rs_install_plan_t* c_plan = InstallSizePlanner::allocate_c_install_plan(verified_res.plan);
    REQUIRE(c_plan != nullptr);
    CHECK(c_plan->app_id == 440);
    CHECK(c_plan->verified == true);
    CHECK(c_plan->depot_count == 2);
    CHECK(c_plan->launch_count == 2);
    InstallSizePlanner::free_c_install_plan(c_plan);

    // Key verification failure marks plan unavailable
    auto verify_fail = [](const std::vector<readysteam::licensing::DepotVerifyQuery>&,
                          std::atomic<bool>&,
                          rs_error_t& err,
                          std::string& reason) {
        err = RS_ERR_NOT_AUTHORIZED;
        reason = "depot_key_denied";
        return false;
    };
    const auto denied_res = InstallSizePlanner::build_plan_with_verifier(
        {440, RS_PLATFORM_WINDOWS},
        apps,
        &entitled,
        true,
        verify_fail,
        cancel);
    CHECK(denied_res.error == RS_ERR_NOT_AUTHORIZED);
    CHECK_FALSE(denied_res.plan.verified);
    CHECK_FALSE(denied_res.plan.available);
    CHECK(denied_res.plan.reason == "depot_key_denied");
}
