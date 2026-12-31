// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Library/OwnedGames.hpp"
#include "Library/PICSBasic.hpp"
#include "Protocol/KeyValue.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace readysteam::content {

enum class SelectionMode {
    ReadyDownloadV1, // Enforces branch=="public", language=="english", architecture=="64", windows/macOS
    Parameterized,   // Allows custom branch, language, architecture for non-READY_DOWNLOAD_V1 callers
};

struct InstallPlanRequest {
    uint32_t app_id{0};
    rs_platform_t platform{RS_PLATFORM_WINDOWS};
    std::string branch{"public"};
    std::string language{"english"};
    std::string architecture{"64"};
    SelectionMode mode{SelectionMode::ReadyDownloadV1};
};

struct SelectedDepot {
    uint32_t depot_id{0};
    uint32_t source_app_id{0};
    uint64_t manifest_id{0};
    uint64_t download_bytes{0};
    uint64_t installed_bytes{0};
    bool encrypted{false};
};

struct InstallPlanModel {
    uint32_t app_id{0};
    rs_platform_t platform{RS_PLATFORM_UNKNOWN};
    std::string platform_name{"unknown"};
    std::string branch{"public"};
    std::string language{"english"};
    std::string architecture{"64"};

    uint64_t download_bytes{0};
    uint64_t installed_bytes{0};
    uint64_t required_bytes{0};
    bool has_download_bytes{false};
    bool has_installed_bytes{false};
    bool has_required_bytes{false};
    bool verified{false};
    bool available{false};
    bool launch_metadata_available{false};

    std::string source{"steam_pics"};
    std::string basis{"selected_depot_payload_totals"};
    std::string status{"unavailable"};
    std::string reason{"metadata_unavailable"};
    std::string fingerprint_sha256;

    std::vector<SelectedDepot> depots;
    std::vector<library::LaunchEntryModel> launch_entries;
    std::vector<std::string> assumptions;
};

class DepotSelector final {
public:
    static constexpr size_t kMaxCandidateDepots = 256;
    static constexpr size_t kMaxSharedDepotDepth = 8;

    static std::string platform_to_string(rs_platform_t platform);
    static rs_platform_t string_to_platform(std::string_view name) noexcept;

    static bool validate_request(const InstallPlanRequest& req, std::string& out_reason);

    static std::vector<library::LaunchEntryModel> extract_launch_entries(const protocol::KeyValue& app_kv);
    static std::unordered_set<rs_platform_t> extract_pics_platforms(const protocol::KeyValue& app_kv);

    static std::string compute_fingerprint(
        uint32_t app_id,
        std::string_view platform_name,
        std::string_view branch,
        std::string_view language,
        std::string_view architecture,
        const std::vector<SelectedDepot>& depots);

    static InstallPlanModel select(
        const InstallPlanRequest& request,
        const std::unordered_map<uint32_t, library::PICSAppRecord>& apps,
        const std::unordered_set<uint32_t>* entitled_depots = nullptr,
        const std::unordered_set<rs_platform_t>* store_platforms = nullptr);
};

} // namespace readysteam::content
