// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "ContentProvider/DepotSelector.hpp"
#include "Core/Logging.hpp"
#include "Library/PICSBasic.hpp"
#include "Library/PICSCache.hpp"
#include "Licensing/DepotKeys.hpp"
#include "Licensing/LicenseList.hpp"
#include "Licensing/PackageEntitlements.hpp"
#include "Networking/SteamCMClient.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace readysteam::content {

struct PlatformOverview {
    InstallPlanModel windows;
    InstallPlanModel macos;
};

struct InstallPlanResult {
    rs_error_t error{RS_OK};
    std::string detail_code;
    InstallPlanModel plan;
};

class InstallSizePlanner final {
public:
    using DepotKeyVerifyFn = std::function<bool(
        const std::vector<licensing::DepotVerifyQuery>& depots,
        std::atomic<bool>& cancel_flag,
        rs_error_t& out_error,
        std::string& out_reason)>;

    // Lightweight offline overview for Windows and macOS (no depot key requests)
    static PlatformOverview build_overview(
        uint32_t app_id,
        const protocol::KeyValue* app_kv);

    static InstallPlanModel build_overview_plan(
        const InstallPlanRequest& request,
        const std::unordered_map<uint32_t, library::PICSAppRecord>& apps,
        const std::unordered_set<rs_platform_t>* store_platforms = nullptr);

    // Offline/injectable install plan builder + verifier
    static InstallPlanResult build_plan_with_verifier(
        const InstallPlanRequest& request,
        const std::unordered_map<uint32_t, library::PICSAppRecord>& apps,
        const std::unordered_set<uint32_t>* entitled_depots,
        bool verify_depot_keys,
        const DepotKeyVerifyFn& verify_keys,
        std::atomic<bool>& cancel_flag,
        const std::unordered_set<rs_platform_t>* store_platforms = nullptr);

    // Online lightweight overview (PICS only, no depot key requests)
    static InstallPlanResult fetch_overview(
        networking::SteamCMClient& cm_client,
        library::PICSBasic& pics,
        library::PICSCache* cache,
        const InstallPlanRequest& request,
        const core::Logger* logger,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(20));

    // Online install plan (PackageEntitlements + PICS + optional DepotKeys verification)
    static InstallPlanResult build_install_plan(
        networking::SteamCMClient& cm_client,
        const licensing::LicenseList& license_list,
        library::PICSBasic& pics,
        library::PICSCache* cache,
        licensing::EntitlementCache* entitlement_cache,
        uint64_t session_epoch,
        const InstallPlanRequest& request,
        bool verify_depot_keys,
        const core::Logger* logger,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(30));

    static rs_install_plan_t* allocate_c_install_plan(const InstallPlanModel& model);
    static void free_c_install_plan(rs_install_plan_t* plan) noexcept;
};

} // namespace readysteam::content
