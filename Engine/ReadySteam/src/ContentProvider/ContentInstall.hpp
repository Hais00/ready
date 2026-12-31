// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "ContentProvider/ChunkDownloader.hpp"
#include "ContentProvider/DepotSelector.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace readysteam::content {

struct ContentInstallRequest {
    InstallPlanRequest selection;
    std::string expected_fingerprint;
    std::string previous_fingerprint;
    uint64_t steam_id{0};
    std::string profile_id;
    std::filesystem::path target;
    std::filesystem::path state_root;
    std::string job_id;
    std::string variant_id;
    rs_content_install_mode_t mode{RS_CONTENT_INSTALL};
    uint64_t reserved_bytes{0};
    uint64_t target_device{0};
    uint64_t target_inode{0};
    std::string target_volume_uuid;
};

struct ContentInstallResult {
    rs_error_t error{RS_OK};
    std::string detail;
    std::string json;
};

struct ContentProgress {
    const char* phase;
    uint64_t completed{0};
    uint64_t total{0};
    uint64_t network{0};
};

struct InstallDepotPayload {
    SelectedDepot selection;
    content_provider::DepotManifest manifest;
    std::array<uint8_t, 32> depot_key{};
    content_provider::ChunkDownloader::ChunkFetchFn fetch_chunk;
    // Only opt into concurrency when fetch_chunk can run on multiple workers.
    // Test fixtures and other providers keep deterministic serial reads.
    size_t max_parallel_fetches{1};
    ~InstallDepotPayload();
};

class ContentInstall final {
public:
    using LoadDepot = std::function<rs_error_t(const SelectedDepot&, InstallDepotPayload&, std::atomic<bool>&)>;
    using Delivery = std::function<void(const ContentProgress&)>;
    using Authorized = std::function<bool()>;

    // Recover an already-authorized publication or read its pinned menu
    // before contacting PICS or the CDN.
    static std::optional<ContentInstallResult> recover(
        const ContentInstallRequest& request, const Authorized& still_authorized, std::atomic<bool>& cancelled);

    // Each depot loader produces a manifest from the authenticated Steam CDN
    // and a private chunk reader. Offline fixtures provide the same interface.
    static ContentInstallResult run(
        const ContentInstallRequest& request,
        const InstallPlanModel& verified_plan,
        const LoadDepot& load_depot,
        const Authorized& still_authorized,
        const Delivery& progress,
        std::atomic<bool>& cancelled);
};

} // namespace readysteam::content
