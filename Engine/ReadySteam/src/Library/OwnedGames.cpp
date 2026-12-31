// SPDX-License-Identifier: GPL-3.0-only
#include "Library/OwnedGames.hpp"
#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"

#include "steammessages_player.steamclient.pb.h"

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <ctime>
#include <mutex>
#include <set>
#include <unordered_set>

namespace readysteam::library {

namespace {

struct OwnedWaitState {
    std::mutex mutex;
    std::condition_variable cv;
    bool done{false};
    protocol::JobResult result;
};

bool serialize_proto(const google::protobuf::MessageLite& msg, std::vector<uint8_t>& out) {
    const size_t size = msg.ByteSizeLong();
    out.resize(size);
    if (size == 0) {
        return true;
    }
    return msg.SerializeToArray(out.data(), static_cast<int>(size));
}

std::string sanitize_language(std::string_view lang) {
    if (lang.empty() || lang.size() > 32) {
        return "english";
    }
    for (unsigned char ch : lang) {
        if (std::isalpha(ch) == 0 && ch != '_' && ch != '-') {
            return "english";
        }
    }
    return core::ascii_tolower(lang);
}

std::string clean_text(std::string_view input, size_t max_len) {
    std::string out;
    out.reserve(std::min(input.size(), max_len));
    bool in_tag = false;
    for (char ch : input) {
        if (ch == '<') {
            in_tag = true;
            continue;
        }
        if (ch == '>') {
            in_tag = false;
            if (!out.empty() && out.back() != ' ') {
                out.push_back(' ');
            }
            continue;
        }
        if (in_tag) {
            continue;
        }
        const unsigned char uc = static_cast<unsigned char>(ch);
        if (uc < 0x20 && ch != '\n' && ch != '\t') {
            continue;
        }
        out.push_back(ch);
        if (out.size() >= max_len) {
            break;
        }
    }
    return std::string(core::trim(out));
}

bool is_40_hex(std::string_view s) noexcept {
    if (s.size() != 40) {
        return false;
    }
    for (unsigned char ch : s) {
        if (!std::isxdigit(ch)) {
            return false;
        }
    }
    return true;
}

std::string sanitize_content_type(std::string_view input) {
    std::string lower = core::ascii_tolower(clean_text(input, 64));
    if (lower.empty()) {
        return {};
    }
    for (unsigned char ch : lower) {
        if (!std::isalnum(ch) && ch != '_') {
            return {};
        }
    }
    return lower;
}

rs_library_kind_t classify_kind(std::string_view content_type) noexcept {
    if (content_type == "game") return RS_LIBRARY_KIND_GAME;
    if (content_type == "demo") return RS_LIBRARY_KIND_DEMO;
    if (content_type == "application" || content_type == "software") return RS_LIBRARY_KIND_APPLICATION;
    if (content_type == "dlc") return RS_LIBRARY_KIND_DLC;
    if (content_type == "tool") return RS_LIBRARY_KIND_TOOL;
    if (content_type == "runtime" || content_type == "redistributable") return RS_LIBRARY_KIND_RUNTIME;
    if (content_type == "support" || content_type == "config" || content_type == "driver" ||
        content_type == "hardware" || content_type == "music" || content_type == "video" ||
        content_type == "series" || content_type == "episode" || content_type == "advertising") {
        return RS_LIBRARY_KIND_SUPPORT;
    }
    return RS_LIBRARY_KIND_UNKNOWN;
}

void collect_os_list(std::string_view os_list, uint32_t& mask) noexcept {
    size_t pos = 0;
    while (pos < os_list.size()) {
        size_t comma = os_list.find(',', pos);
        if (comma == std::string_view::npos) {
            comma = os_list.size();
        }
        const std::string token = core::ascii_tolower(core::trim(os_list.substr(pos, comma - pos)));
        if (token == "windows") {
            mask |= RS_PLATFORM_MASK_WINDOWS;
        } else if (token == "macos" || token == "mac" || token == "osx") {
            mask |= RS_PLATFORM_MASK_MACOS;
        } else if (token == "linux") {
            mask |= RS_PLATFORM_MASK_LINUX;
        }
        pos = comma + 1;
    }
}

uint32_t parse_platforms_mask(const protocol::KeyValue& kv) {
    uint32_t mask = 0;
    if (!kv.is_valid()) {
        return 0;
    }
    collect_os_list(kv["common"]["oslist"].as_string(), mask);
    collect_os_list(kv["extended"]["validoslist"].as_string(), mask);
    for (const auto& launch : kv["config"]["launch"].children) {
        collect_os_list(launch["config"]["oslist"].as_string(), mask);
        collect_os_list(launch["oslist"].as_string(), mask);
    }
    for (const auto& depot : kv["depots"].children) {
        collect_os_list(depot["config"]["oslist"].as_string(), mask);
    }
    return mask;
}

bool is_safe_asset_path(std::string_view path) noexcept {
    if (path.empty() || path.size() > 256 || path.find("..") != std::string_view::npos) {
        return false;
    }
    static constexpr std::string_view kExts[] = {".jpg", ".jpeg", ".png", ".webp", ".avif"};
    const std::string lower = core::ascii_tolower(path);
    bool ext_ok = false;
    for (auto ext : kExts) {
        if (lower.size() >= ext.size() &&
            lower.compare(lower.size() - ext.size(), ext.size(), ext) == 0) {
            ext_ok = true;
            break;
        }
    }
    if (!ext_ok) {
        return false;
    }
    for (unsigned char ch : path) {
        if (!std::isalnum(ch) && ch != '/' && ch != '_' && ch != '-' && ch != '.') {
            return false;
        }
    }
    return true;
}

bool is_allowed_image_url(std::string_view url) noexcept {
    if (url.empty() || url.size() > 2048 || url.rfind("https://", 0) != 0) {
        return false;
    }
    if (url.find('#') != std::string_view::npos || url.find('@') != std::string_view::npos) {
        return false;
    }
    const size_t host_start = 8;
    const size_t slash = url.find('/', host_start);
    const std::string_view host = (slash == std::string_view::npos)
        ? url.substr(host_start)
        : url.substr(host_start, slash - host_start);
    if (host.find(':') != std::string_view::npos) {
        return false;
    }
    const std::string lower_host = core::ascii_tolower(host);
    auto ends_with = [&](std::string_view suffix) {
        return lower_host.size() >= suffix.size() &&
            lower_host.compare(lower_host.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    return ends_with(".steamstatic.com") || ends_with(".steamusercontent.com");
}

std::string resolve_asset_url(
    uint32_t app_id,
    const protocol::KeyValue& common,
    std::string_view key) {
    if (!common.is_valid()) {
        return {};
    }
    for (std::string_view group : {"library_assets_full", "library_assets"}) {
        const auto& node = common[group][key];
        if (!node.is_valid()) {
            continue;
        }
        const std::string candidates[] = {
            node.as_string(),
            node["english"].as_string(),
            node["image"]["english"].as_string(),
            node["image"].as_string(),
        };
        for (const auto& cand : candidates) {
            std::string trimmed = std::string(core::trim(cand));
            if (trimmed.empty()) {
                continue;
            }
            if (trimmed == "en" || trimmed == "english") {
                if (key == "library_capsule") trimmed = "library_600x900.jpg";
                else if (key == "library_hero") trimmed = "library_hero.jpg";
                else if (key == "header") trimmed = "header.jpg";
                else trimmed.clear();
            }
            if (trimmed.empty()) {
                continue;
            }
            if (is_allowed_image_url(trimmed)) {
                return trimmed;
            }
            if (is_safe_asset_path(trimmed)) {
                return "https://cdn.akamai.steamstatic.com/steam/apps/" +
                       std::to_string(app_id) + "/" + trimmed;
            }
        }
    }
    return {};
}

std::vector<std::string> extract_associations(const protocol::KeyValue& common, std::string_view type) {
    std::vector<std::string> out;
    if (!common.is_valid()) {
        return out;
    }
    std::unordered_set<std::string> seen;
    for (const auto& child : common["associations"].children) {
        if (!core::ascii_iequals(child["type"].as_string(), type)) {
            continue;
        }
        std::string name = clean_text(child["name"].as_string(), 256);
        if (!name.empty() && seen.insert(name).second) {
            out.push_back(std::move(name));
            if (out.size() >= 64) {
                break;
            }
        }
    }
    return out;
}

std::string format_unix_date(int64_t unix_sec) {
    if (unix_sec <= 0) {
        return {};
    }
    std::time_t t = static_cast<std::time_t>(unix_sec);
    std::tm tm_utc{};
#if defined(_WIN32)
    if (gmtime_s(&tm_utc, &t) != 0) {
        return {};
    }
#else
    if (!gmtime_r(&t, &tm_utc)) {
        return {};
    }
#endif
    char buf[32];
    if (std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm_utc) == 0) {
        return {};
    }
    return std::string(buf);
}

} // namespace

LibraryGameModel OwnedGames::build_game_model(
    uint32_t app_id,
    const protocol::KeyValue* kv,
    const OwnedGameEntry* owned,
    bool owned_list_available,
    bool package_member,
    bool package_membership_complete) {
    LibraryGameModel model;
    model.app_id = app_id;
    model.license_package_member = package_member;
    model.license_membership_complete = package_membership_complete;
    model.owned_game_list_available = owned_list_available;
    model.owned_game_listed = owned_list_available && (owned != nullptr);
    model.membership_source = (owned != nullptr) ? "cm_player" : "package_license";
    model.store_url = "https://store.steampowered.com/app/" + std::to_string(app_id) + "/";

    const protocol::KeyValue& common = (kv && kv->is_valid())
        ? (*kv)["common"]
        : protocol::KeyValue::invalid();

    if (kv && kv->is_valid()) {
        model.platforms_mask = parse_platforms_mask(*kv);
    }

    model.title = clean_text(common["name"].as_string(), 512);
    if (model.title.empty() && owned != nullptr) {
        model.title = clean_text(owned->name, 512);
    }

    model.content_type = sanitize_content_type(common["type"].as_string());
    model.library_kind = classify_kind(model.content_type);
    model.classification_source = (model.library_kind != RS_LIBRARY_KIND_UNKNOWN) ? "pics" : "unknown";
    if (model.library_kind == RS_LIBRARY_KIND_UNKNOWN && owned != nullptr) {
        model.library_kind = RS_LIBRARY_KIND_GAME;
        model.classification_source = "cm_player";
    }
    model.content_info_unavailable =
        (model.library_kind == RS_LIBRARY_KIND_UNKNOWN) || model.title.empty();

    std::string icon_hash = common["icon"].as_string();
    if (!is_40_hex(icon_hash)) {
        if (owned != nullptr && is_40_hex(owned->icon_hash)) {
            icon_hash = owned->icon_hash;
        } else {
            icon_hash.clear();
        }
    }
    if (!icon_hash.empty()) {
        model.icon_url = "https://cdn.akamai.steamstatic.com/steamcommunity/public/images/apps/" +
                         std::to_string(app_id) + "/" + icon_hash + ".jpg";
    }

    std::string capsule = resolve_asset_url(app_id, common, "library_capsule");
    std::string hero = resolve_asset_url(app_id, common, "library_hero");
    std::string banner = resolve_asset_url(app_id, common, "header");

    const std::string fallback_capsule =
        "https://cdn.akamai.steamstatic.com/steam/apps/" + std::to_string(app_id) + "/library_600x900.jpg";
    const std::string fallback_banner =
        "https://cdn.akamai.steamstatic.com/steam/apps/" + std::to_string(app_id) + "/header.jpg";

    model.artwork_fallbacks_unverified = capsule.empty() || banner.empty();
    model.capsule_url = capsule.empty() ? fallback_capsule : std::move(capsule);
    model.hero_url = hero.empty() ? model.icon_url : std::move(hero);
    model.banner_url = banner.empty() ? fallback_banner : std::move(banner);

    model.developers = extract_associations(common, "developer");
    model.publishers = extract_associations(common, "publisher");
    if (kv && kv->is_valid()) {
        if (model.developers.empty()) {
            std::string legacy = clean_text((*kv)["extended"]["developer"].as_string(), 256);
            if (!legacy.empty()) {
                model.developers.push_back(std::move(legacy));
            }
        }
        if (model.publishers.empty()) {
            std::string legacy = clean_text((*kv)["extended"]["publisher"].as_string(), 256);
            if (!legacy.empty()) {
                model.publishers.push_back(std::move(legacy));
            }
        }
        for (const auto& launch : (*kv)["config"]["launch"].children) {
            LaunchEntryModel entry;
            entry.executable = launch["executable"].as_string();
            entry.arguments = launch["arguments"].as_string();
            entry.working_dir = launch["workingdir"].as_string();
            entry.launch_type = launch["type"].as_string();
            entry.description = launch["description"].as_string();
            entry.os_list = launch["config"]["oslist"].as_string();
            entry.os_arch = launch["config"]["osarch"].as_string();
            model.launch_entries.push_back(std::move(entry));
        }
    }

    const int64_t released_unix = common["steam_release_date"].as_int64(0);
    if (released_unix > 0) {
        model.release_date = format_unix_date(released_unix);
    }

    model.short_description = clean_text(common["short_description"].as_string(), 8192);
    model.description = clean_text(common["description"].as_string(), 65536);
    if (model.description.empty()) {
        model.description = model.short_description;
    }
    model.description_unavailable = model.description.empty();

    if (owned != nullptr) {
        const auto now_unix = static_cast<int64_t>(std::time(nullptr));
        if (owned->last_played_unix >= 1041379200u &&
            static_cast<int64_t>(owned->last_played_unix) <= now_unix + 300) {
            model.last_played_unix = owned->last_played_unix;
        }
        model.playtime_minutes = owned->playtime_minutes;
    }

    return model;
}

LibraryFetchResult OwnedGames::fetch_library(
    networking::SteamCMClient& cm_client,
    const licensing::LicenseList& license_list,
    PICSBasic& pics,
    const core::Logger* logger,
    const LibraryFetchOptions& options,
    const PageCallback& on_page,
    std::atomic<bool>& cancel_flag) {
    LibraryFetchResult res;
    if (cancel_flag.load(std::memory_order_acquire)) {
        res.error = RS_ERR_CANCELLED;
        res.detail_code = "cancelled";
        return res;
    }

    const uint64_t self_id = cm_client.steam_id();
    if (!cm_client.is_connected() || !core::is_valid_individual_steam_id(self_id)) {
        res.error = RS_ERR_NOT_ONLINE;
        res.detail_code = "not_online";
        return res;
    }

    const auto total_timeout = options.timeout.count() > 0
        ? options.timeout
        : std::chrono::seconds(60);
    const auto deadline = std::chrono::steady_clock::now() + total_timeout;

    // 1. Player.GetOwnedGames#1
    std::unordered_map<uint32_t, OwnedGameEntry> owned_games;
    bool owned_available = false;
    {
        CPlayer_GetOwnedGames_Request req;
        req.set_steamid(self_id);
        req.set_include_appinfo(true);
        req.set_include_extended_appinfo(true);
        req.set_skip_unvetted_apps(false);
        req.set_include_free_sub(options.include_free_sub);
        req.set_include_played_free_games(options.include_played_free_games);
        req.set_include_family_licenses(false);
        req.set_language(sanitize_language(options.language));

        std::vector<uint8_t> bytes;
        if (!serialize_proto(req, bytes)) {
            res.error = RS_ERR_INTERNAL;
            res.detail_code = "serialize_failed";
            return res;
        }

        auto wait_state = std::make_shared<OwnedWaitState>();
        const uint64_t job_id = cm_client.send_service_method(
            "Player.GetOwnedGames#1",
            bytes,
            true,
            [wait_state](protocol::JobResult&& jr) {
                std::lock_guard<std::mutex> lock(wait_state->mutex);
                wait_state->result = std::move(jr);
                wait_state->done = true;
                wait_state->cv.notify_all();
            },
            std::chrono::seconds(15));

        if (job_id != protocol::kInvalidJobId) {
            std::unique_lock<std::mutex> lock(wait_state->mutex);
            while (!wait_state->done) {
                if (cancel_flag.load(std::memory_order_acquire)) {
                    lock.unlock();
                    cm_client.cancel_job(job_id);
                    res.error = RS_ERR_CANCELLED;
                    res.detail_code = "cancelled";
                    return res;
                }
                wait_state->cv.wait_for(lock, std::chrono::milliseconds(50));
            }
            if (wait_state->result.status == protocol::JobStatus::Completed) {
                const auto er = static_cast<core::EResult>(wait_state->result.packet.proto_header.eresult());
                if (er == core::EResult::OK) {
                    CPlayer_GetOwnedGames_Response resp;
                    if (resp.ParseFromArray(
                            wait_state->result.packet.body.data(),
                            static_cast<int>(wait_state->result.packet.body.size())) &&
                        static_cast<uint32_t>(resp.games_size()) <= RS_MAX_LIBRARY_ITEMS &&
                        (!resp.has_game_count() ||
                         resp.game_count() == static_cast<uint32_t>(resp.games_size()))) {
                        bool valid = true;
                        for (const auto& g : resp.games()) {
                            if (g.appid() <= 0) {
                                valid = false;
                                break;
                            }
                            OwnedGameEntry entry;
                            entry.app_id = static_cast<uint32_t>(g.appid());
                            entry.name = clean_text(g.name(), 512);
                            entry.icon_hash = g.img_icon_url();
                            entry.capsule_filename = g.capsule_filename();
                            entry.last_played_unix = g.rtime_last_played();
                            entry.playtime_minutes = g.playtime_forever() > 0
                                ? static_cast<uint32_t>(g.playtime_forever())
                                : 0u;
                            if (!owned_games.emplace(entry.app_id, std::move(entry)).second) {
                                valid = false;
                                break;
                            }
                        }
                        if (valid) {
                            owned_available = true;
                        } else {
                            owned_games.clear();
                        }
                    }
                }
            }
        }
    }

    if (cancel_flag.load(std::memory_order_acquire)) {
        res.error = RS_ERR_CANCELLED;
        res.detail_code = "cancelled";
        return res;
    }

    // 2. Collect package app IDs from ClientLicenseList + PICS package info.
    std::set<uint32_t> package_app_ids;
    bool package_membership_complete = true;

    core::EResult license_eresult = core::EResult::Invalid;
    std::vector<licensing::LicenseEntry> licenses;
    const auto license_wait_ms = std::min<std::chrono::milliseconds>(
        std::chrono::seconds(10),
        std::max<std::chrono::milliseconds>(
            std::chrono::milliseconds(100),
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now())));

    if (license_list.wait_ready(license_wait_ms, cancel_flag, license_eresult, licenses) &&
        license_eresult == core::EResult::OK) {
        constexpr size_t kPkgChunk = 100;
        for (size_t i = 0; i < licenses.size(); i += kPkgChunk) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                res.error = RS_ERR_CANCELLED;
                res.detail_code = "cancelled";
                return res;
            }
            const size_t end = std::min(licenses.size(), i + kPkgChunk);
            std::vector<uint32_t> missing_tokens;
            for (size_t j = i; j < end; ++j) {
                if (licenses[j].access_token == 0) {
                    missing_tokens.push_back(licenses[j].package_id);
                }
            }
            PICSAccessTokens tokens;
            if (!missing_tokens.empty()) {
                pics.fetch_access_tokens(
                    cm_client, {}, missing_tokens, tokens, cancel_flag, std::chrono::seconds(10));
            }
            std::vector<PICSQuery> pkg_queries;
            pkg_queries.reserve(end - i);
            for (size_t j = i; j < end; ++j) {
                uint64_t tok = licenses[j].access_token;
                if (tok == 0) {
                    auto it = tokens.package_tokens.find(licenses[j].package_id);
                    if (it != tokens.package_tokens.end()) {
                        tok = it->second;
                    }
                }
                pkg_queries.push_back(PICSQuery{licenses[j].package_id, tok});
            }
            PICSProductInfoResult pkg_info;
            if (!pics.fetch_product_info(
                    cm_client, {}, pkg_queries, pkg_info, cancel_flag, std::chrono::seconds(15))) {
                package_membership_complete = false;
                if (logger) {
                    logger->warn("OwnedGames", "Package PICS info lookup incomplete");
                }
                break;
            }
            for (const auto& [pkg_id, rec] : pkg_info.packages) {
                if (!rec.kv.is_valid()) {
                    continue;
                }
                for (const auto& child : rec.kv["appids"].children) {
                    const uint32_t aid = child.as_uint(0);
                    if (aid > 0) {
                        package_app_ids.insert(aid);
                    }
                }
            }
        }
    } else {
        if (cancel_flag.load(std::memory_order_acquire)) {
            res.error = RS_ERR_CANCELLED;
            res.detail_code = "cancelled";
            return res;
        }
        package_membership_complete = false;
        if (!owned_available || owned_games.empty()) {
            res.error = !cm_client.is_connected() ? RS_ERR_DISCONNECTED : RS_ERR_NETWORK;
            res.detail_code = "licenses_unavailable";
            return res;
        }
    }

    // 3. Union app IDs
    std::set<uint32_t> all_ids = package_app_ids;
    if (owned_available) {
        for (const auto& [aid, _] : owned_games) {
            if (aid > 0) {
                all_ids.insert(aid);
            }
        }
    }
    all_ids.erase(0);

    if (all_ids.size() > RS_MAX_LIBRARY_ITEMS) {
        res.error = RS_ERR_PROTOCOL;
        res.detail_code = "library_too_large";
        return res;
    }

    std::vector<uint32_t> ordered_ids(all_ids.begin(), all_ids.end());
    const uint32_t total_games = static_cast<uint32_t>(ordered_ids.size());

    if (ordered_ids.empty()) {
        if (on_page) {
            LibraryPageModel empty_page;
            empty_page.total_games = 0;
            empty_page.page_index = 0;
            empty_page.is_final_page = true;
            empty_page.license_membership_complete = package_membership_complete;
            on_page(empty_page);
        }
        res.error = RS_OK;
        res.steam_eresult = static_cast<uint32_t>(core::EResult::OK);
        return res;
    }

    // 4. Enrich with PICS app info in chunks of 50 (or configured page size if paged)
    const size_t pics_chunk = 50;
    const size_t page_limit = options.paged
        ? std::clamp<size_t>(options.page_size == 0 ? 50 : options.page_size, 1, 250)
        : ordered_ids.size();

    std::vector<LibraryGameModel> accumulated;
    if (!options.paged) {
        accumulated.reserve(ordered_ids.size());
    }

    uint32_t page_index = 0;
    std::vector<LibraryGameModel> current_page_games;

    for (size_t offset = 0; offset < ordered_ids.size(); offset += pics_chunk) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            res.error = RS_ERR_CANCELLED;
            res.detail_code = "cancelled";
            return res;
        }
        const size_t end = std::min(ordered_ids.size(), offset + pics_chunk);
        std::vector<uint32_t> chunk_ids(
            ordered_ids.begin() + static_cast<std::ptrdiff_t>(offset),
            ordered_ids.begin() + static_cast<std::ptrdiff_t>(end));

        PICSAccessTokens tokens;
        pics.fetch_access_tokens(
            cm_client, chunk_ids, {}, tokens, cancel_flag, std::chrono::seconds(10));

        std::vector<PICSQuery> app_queries;
        app_queries.reserve(chunk_ids.size());
        for (uint32_t aid : chunk_ids) {
            uint64_t tok = 0;
            auto it = tokens.app_tokens.find(aid);
            if (it != tokens.app_tokens.end()) {
                tok = it->second;
            }
            app_queries.push_back(PICSQuery{aid, tok});
        }

        PICSProductInfoResult app_info;
        if (!pics.fetch_product_info(
                cm_client, app_queries, {}, app_info, cancel_flag, std::chrono::seconds(15))) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                res.error = RS_ERR_CANCELLED;
                res.detail_code = "cancelled";
                return res;
            }
            // Keep graceful degradation if PICS chunk fails
            app_info.apps.clear();
        }

        for (uint32_t aid : chunk_ids) {
            const protocol::KeyValue* kv_ptr = nullptr;
            auto kv_it = app_info.apps.find(aid);
            if (kv_it != app_info.apps.end() && kv_it->second.kv.is_valid()) {
                kv_ptr = &kv_it->second.kv;
            }
            const OwnedGameEntry* owned_ptr = nullptr;
            auto owned_it = owned_games.find(aid);
            if (owned_it != owned_games.end()) {
                owned_ptr = &owned_it->second;
            }
            const bool pkg_member = package_app_ids.find(aid) != package_app_ids.end();
            LibraryGameModel game = build_game_model(
                aid, kv_ptr, owned_ptr, owned_available, pkg_member, package_membership_complete);

            if (options.paged) {
                current_page_games.push_back(std::move(game));
                const bool is_very_last = (end == ordered_ids.size()) &&
                    (aid == chunk_ids.back());
                if (current_page_games.size() >= page_limit || is_very_last) {
                    if (on_page) {
                        LibraryPageModel page;
                        page.total_games = total_games;
                        page.page_index = page_index++;
                        page.is_final_page = is_very_last;
                        page.license_membership_complete = package_membership_complete;
                        page.games = std::move(current_page_games);
                        on_page(page);
                    }
                    current_page_games.clear();
                }
            } else {
                accumulated.push_back(std::move(game));
            }
        }
    }

    if (!options.paged && on_page) {
        LibraryPageModel page;
        page.total_games = total_games;
        page.page_index = 0;
        page.is_final_page = true;
        page.license_membership_complete = package_membership_complete;
        page.games = std::move(accumulated);
        on_page(page);
    }

    res.error = RS_OK;
    res.steam_eresult = static_cast<uint32_t>(core::EResult::OK);
    return res;
}

} // namespace readysteam::library
