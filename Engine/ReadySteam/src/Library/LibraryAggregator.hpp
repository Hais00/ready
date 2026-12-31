// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "ContentProvider/InstallSizePlanner.hpp"
#include "Core/Logging.hpp"
#include "Library/OwnedGames.hpp"
#include "Library/PICSBasic.hpp"
#include "Library/PICSCache.hpp"
#include "Licensing/LicenseList.hpp"
#include "Licensing/PackageEntitlements.hpp"
#include "Networking/SteamCMClient.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace readysteam::library {

struct OwnedGamesSnapshot {
    bool available{false};
    std::string status{"unavailable"};
    std::unordered_map<uint32_t, OwnedGameEntry> games;
};

struct AggregatedLibraryPage {
    LibraryPageModel page;
    std::vector<content::PlatformOverview> size_overviews; // Parallel to page.games
    std::unordered_set<uint32_t> entitled_ids;
};

class AsyncLibraryTask final {
public:
    AsyncLibraryTask() = default;
    ~AsyncLibraryTask();

    AsyncLibraryTask(const AsyncLibraryTask&) = delete;
    AsyncLibraryTask& operator=(const AsyncLibraryTask&) = delete;
    AsyncLibraryTask(AsyncLibraryTask&&) noexcept = default;
    AsyncLibraryTask& operator=(AsyncLibraryTask&&) noexcept = default;

    void cancel();
    bool is_done() const noexcept;
    LibraryFetchResult wait();

private:
    friend class LibraryAggregator;

    struct SharedState {
        std::atomic<bool> cancel_flag{false};
        std::atomic<bool> done{false};
        LibraryFetchResult result;
    };

    std::shared_ptr<SharedState> state_;
    std::thread worker_;
};

class LibraryAggregator final {
public:
    using PageCallback = std::function<void(const AggregatedLibraryPage&)>;
    using CompletionCallback = std::function<void(const LibraryFetchResult&)>;

    using FetchOwnedFn = std::function<OwnedGamesSnapshot(std::atomic<bool>& cancel_flag)>;
    using FetchPackageAppsFn = std::function<bool(
        std::unordered_set<uint32_t>& out_package_app_ids,
        std::unordered_set<uint32_t>& out_entitled_ids,
        bool& out_membership_complete,
        std::atomic<bool>& cancel_flag)>;
    using FetchAppsFn = std::function<bool(
        const std::vector<uint32_t>& app_ids,
        std::unordered_map<uint32_t, PICSAppRecord>& out_apps,
        std::atomic<bool>& cancel_flag)>;

    // Offline / injectable aggregation pipeline
    static LibraryFetchResult collect_with_providers(
        const FetchOwnedFn& fetch_owned,
        const FetchPackageAppsFn& fetch_packages,
        const FetchAppsFn& fetch_apps,
        PICSCache* cache,
        const LibraryFetchOptions& options,
        const PageCallback& on_page,
        std::atomic<bool>& cancel_flag);

    // Synchronous worker-thread aggregation over CM + PICSBasic + PICSCache + LicenseList
    static LibraryFetchResult collect(
        networking::SteamCMClient& cm_client,
        const licensing::LicenseList& license_list,
        PICSBasic& pics,
        PICSCache* cache,
        licensing::EntitlementCache* entitlement_cache,
        uint64_t session_epoch,
        const core::Logger* logger,
        const LibraryFetchOptions& options,
        const PageCallback& on_page,
        std::atomic<bool>& cancel_flag);

    // Non-blocking async aggregation (returns immediately with cancellable task handle)
    static std::unique_ptr<AsyncLibraryTask> collect_async(
        networking::SteamCMClient& cm_client,
        const licensing::LicenseList& license_list,
        PICSBasic& pics,
        PICSCache* cache,
        licensing::EntitlementCache* entitlement_cache,
        uint64_t session_epoch,
        const core::Logger* logger,
        const LibraryFetchOptions& options,
        PageCallback on_page,
        CompletionCallback on_complete = {});

    // Non-blocking async aggregation with injectable providers (for offline tests/adapters)
    static std::unique_ptr<AsyncLibraryTask> collect_async_with_providers(
        FetchOwnedFn fetch_owned,
        FetchPackageAppsFn fetch_packages,
        FetchAppsFn fetch_apps,
        PICSCache* cache,
        const LibraryFetchOptions& options,
        PageCallback on_page,
        CompletionCallback on_complete = {});
};

} // namespace readysteam::library
