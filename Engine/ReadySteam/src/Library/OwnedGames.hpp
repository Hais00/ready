// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Library/PICSBasic.hpp"
#include "Licensing/LicenseList.hpp"
#include "Networking/SteamCMClient.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace readysteam::library {

struct OwnedGameEntry {
    uint32_t app_id{0};
    std::string name;
    std::string icon_hash;
    std::string capsule_filename;
    uint32_t last_played_unix{0};
    uint32_t playtime_minutes{0};
};

struct LaunchEntryModel {
    std::string executable;
    std::string arguments;
    std::string working_dir;
    std::string launch_type;
    std::string description;
    std::string os_list;
    std::string os_arch;
};

struct LibraryGameModel {
    uint32_t app_id{0};
    rs_library_kind_t library_kind{RS_LIBRARY_KIND_UNKNOWN};
    uint32_t platforms_mask{0};
    uint32_t last_played_unix{0};
    uint32_t playtime_minutes{0};
    bool license_package_member{false};
    bool license_membership_complete{true};
    bool owned_game_list_available{false};
    bool owned_game_listed{false};
    bool content_info_unavailable{false};
    bool description_unavailable{true};
    bool artwork_fallbacks_unverified{true};

    std::string title;
    std::string short_description;
    std::string description;
    std::string release_date;
    std::string store_url;
    std::string icon_url;
    std::string capsule_url;
    std::string hero_url;
    std::string banner_url;
    std::string content_type;
    std::string classification_source;
    std::string membership_source;

    std::vector<std::string> developers;
    std::vector<std::string> publishers;
    std::vector<LaunchEntryModel> launch_entries;
};

struct LibraryPageModel {
    uint32_t total_games{0};
    uint32_t page_index{0};
    bool is_final_page{true};
    bool license_membership_complete{true};
    std::vector<LibraryGameModel> games;
};

struct LibraryFetchOptions {
    bool paged{false};
    bool include_free_sub{true};
    bool include_played_free_games{true};
    uint32_t page_size{250};
    std::string language{"english"};
    std::chrono::milliseconds timeout{std::chrono::seconds(60)};
};

struct LibraryFetchResult {
    rs_error_t error{RS_OK};
    uint32_t steam_eresult{0};
    std::string detail_code;
};

class OwnedGames final {
public:
    using PageCallback = std::function<void(const LibraryPageModel&)>;

    static LibraryFetchResult fetch_library(
        networking::SteamCMClient& cm_client,
        const licensing::LicenseList& license_list,
        PICSBasic& pics,
        const core::Logger* logger,
        const LibraryFetchOptions& options,
        const PageCallback& on_page,
        std::atomic<bool>& cancel_flag);

    static LibraryGameModel build_game_model(
        uint32_t app_id,
        const protocol::KeyValue* kv,
        const OwnedGameEntry* owned,
        bool owned_list_available,
        bool package_member,
        bool package_membership_complete);
};

} // namespace readysteam::library
