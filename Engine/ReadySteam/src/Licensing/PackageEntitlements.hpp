// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Library/PICSBasic.hpp"
#include "Library/PICSCache.hpp"
#include "Licensing/LicenseList.hpp"
#include "Networking/SteamCMClient.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace readysteam::licensing {

struct PackageExtendedFlags {
    uint32_t package_id{0};
    bool free_weekend{false};
    bool exclude_from_sharing{false};
    bool allow_cross_region_trading{false};
    std::string territory_code;
    std::unordered_map<std::string, std::string> raw_flags;
};

struct PackageEntitlementResult {
    rs_error_t error{RS_OK};
    std::string reason;
    std::unordered_set<uint32_t> entitled_ids; // Union of appids + depotids (matching SteamInstallSizes.cs)
    std::unordered_set<uint32_t> app_ids;
    std::unordered_set<uint32_t> depot_ids;
    std::unordered_map<uint32_t, PackageExtendedFlags> extended;
};

// Session/account-scoped entitlement cache (matching SteamSizeEntitlementCache)
class EntitlementCache final {
public:
    std::optional<std::unordered_set<uint32_t>> get(uint64_t session_epoch, uint64_t steam_id) const;
    bool get_full(
        uint64_t session_epoch,
        uint64_t steam_id,
        std::unordered_set<uint32_t>& out_entitled_ids,
        std::unordered_set<uint32_t>& out_app_ids) const;
    void store(
        uint64_t session_epoch,
        uint64_t steam_id,
        const std::unordered_set<uint32_t>& ids,
        const std::unordered_set<uint32_t>& app_ids = {});
    void invalidate();

private:
    mutable std::mutex mutex_;
    uint64_t session_epoch_{0};
    uint64_t steam_id_{0};
    bool valid_{false};
    std::unordered_set<uint32_t> entitled_ids_;
    std::unordered_set<uint32_t> app_ids_;
};

class PackageEntitlements final {
public:
    static constexpr size_t kMaxSharedDepth = 8;
    static constexpr size_t kMaxSharedTotalApps = 512;
    static constexpr size_t kPackageChunkSize = 100;

    using FetchAppsFn = std::function<bool(
        const std::vector<uint32_t>& app_ids,
        std::unordered_map<uint32_t, library::PICSAppRecord>& out_apps,
        std::atomic<bool>& cancel_flag)>;

    // Pure offline package entitlement resolver
    static PackageEntitlementResult resolve_package_entitlements(
        const std::vector<uint32_t>& requested_package_ids,
        const std::unordered_map<uint32_t, library::PICSPackageRecord>& packages);

    // Pure helper to discover next-hop depotfromapp parents within the 512-app guard
    static std::vector<uint32_t> collect_shared_depot_parents(
        const std::unordered_map<uint32_t, library::PICSAppRecord>& apps,
        const std::unordered_set<uint32_t>& already_requested,
        size_t max_total_apps = kMaxSharedTotalApps);

    // Shared depotfromapp resolution up to depth 8, max 512 total apps
    static bool resolve_with_shared_apps(
        const std::vector<uint32_t>& initial_app_ids,
        const FetchAppsFn& fetch_apps,
        std::unordered_map<uint32_t, library::PICSAppRecord>& out_apps,
        std::atomic<bool>& cancel_flag);

    // Online entitlement resolution via LicenseList + PICSCache + PICSBasic
    static PackageEntitlementResult fetch_entitlements(
        networking::SteamCMClient& cm_client,
        const LicenseList& license_list,
        library::PICSBasic& pics,
        library::PICSCache* cache,
        EntitlementCache* entitlement_cache,
        uint64_t session_epoch,
        const core::Logger* logger,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(30));

    // Online helper to fetch app records + shared depotfromapp parents
    static bool fetch_apps_with_shared(
        networking::SteamCMClient& cm_client,
        library::PICSBasic& pics,
        library::PICSCache* cache,
        const std::vector<uint32_t>& initial_app_ids,
        std::unordered_map<uint32_t, library::PICSAppRecord>& out_apps,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(20));
};

} // namespace readysteam::licensing
