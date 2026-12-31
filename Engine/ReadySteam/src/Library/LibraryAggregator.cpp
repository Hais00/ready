// SPDX-License-Identifier: GPL-3.0-only
#include "Library/LibraryAggregator.hpp"
#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"

#include "steammessages_player.steamclient.pb.h"

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <mutex>
#include <set>

namespace readysteam::library {

namespace {

struct OwnedRpcWaitState {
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

std::string clean_owned_name(std::string_view input, size_t max_len) {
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

OwnedGamesSnapshot fetch_owned_games_online(
    networking::SteamCMClient& cm_client,
    std::string_view language,
    std::atomic<bool>& cancel_flag) {
    OwnedGamesSnapshot snap;
    const uint64_t self_id = cm_client.steam_id();
    if (!cm_client.is_connected() || !core::is_valid_individual_steam_id(self_id)) {
        return snap;
    }

    CPlayer_GetOwnedGames_Request req;
    req.set_steamid(self_id);
    req.set_include_appinfo(true);
    req.set_include_extended_appinfo(true);
    req.set_skip_unvetted_apps(false);
    req.set_include_free_sub(true);
    req.set_include_played_free_games(true);
    req.set_include_family_licenses(false);
    req.set_language(sanitize_language(language));

    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        return snap;
    }

    auto state = std::make_shared<OwnedRpcWaitState>();
    const uint64_t job_id = cm_client.send_service_method(
        "Player.GetOwnedGames#1",
        bytes,
        true,
        [state](protocol::JobResult&& jr) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->result = std::move(jr);
            state->done = true;
            state->cv.notify_all();
        },
        std::chrono::seconds(15));

    if (job_id == protocol::kInvalidJobId) {
        return snap;
    }

    {
        std::unique_lock<std::mutex> lock(state->mutex);
        while (!state->done) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                lock.unlock();
                cm_client.cancel_job(job_id);
                snap.status = "cancelled";
                return snap;
            }
            state->cv.wait_for(lock, std::chrono::milliseconds(50));
        }
    }

    if (state->result.status == protocol::JobStatus::TimedOut) {
        snap.status = "timeout";
        return snap;
    }
    if (state->result.status != protocol::JobStatus::Completed) {
        return snap;
    }

    const auto er = static_cast<core::EResult>(state->result.packet.proto_header.eresult());
    if (er != core::EResult::OK) {
        return snap;
    }

    CPlayer_GetOwnedGames_Response resp;
    if (!resp.ParseFromArray(
            state->result.packet.body.data(),
            static_cast<int>(state->result.packet.body.size()))) {
        snap.status = "invalid_response";
        return snap;
    }
    if (static_cast<uint32_t>(resp.games_size()) > RS_MAX_LIBRARY_ITEMS ||
        (resp.has_game_count() && resp.game_count() != static_cast<uint32_t>(resp.games_size()))) {
        snap.status = "invalid_response";
        return snap;
    }

    std::unordered_map<uint32_t, OwnedGameEntry> parsed;
    parsed.reserve(static_cast<size_t>(resp.games_size()));
    for (const auto& g : resp.games()) {
        if (g.appid() <= 0) {
            snap.status = "invalid_response";
            return snap;
        }
        OwnedGameEntry entry;
        entry.app_id = static_cast<uint32_t>(g.appid());
        entry.name = clean_owned_name(g.name(), 512);
        entry.icon_hash = g.img_icon_url();
        entry.capsule_filename = g.capsule_filename();
        entry.last_played_unix = g.rtime_last_played();
        entry.playtime_minutes = g.playtime_forever() > 0
            ? static_cast<uint32_t>(g.playtime_forever())
            : 0u;
        if (!parsed.emplace(entry.app_id, std::move(entry)).second) {
            snap.status = "invalid_response";
            return snap;
        }
    }

    snap.available = true;
    snap.status = "available";
    snap.games = std::move(parsed);
    return snap;
}

} // namespace

AsyncLibraryTask::~AsyncLibraryTask() {
    cancel();
    if (worker_.joinable()) {
        if (worker_.get_id() == std::this_thread::get_id()) {
            worker_.detach();
        } else {
            worker_.join();
        }
    }
}

void AsyncLibraryTask::cancel() {
    if (state_) {
        state_->cancel_flag.store(true, std::memory_order_release);
    }
}

bool AsyncLibraryTask::is_done() const noexcept {
    return !state_ || state_->done.load(std::memory_order_acquire);
}

LibraryFetchResult AsyncLibraryTask::wait() {
    if (worker_.joinable()) {
        worker_.join();
    }
    if (!state_) {
        return {};
    }
    return state_->result;
}

LibraryFetchResult LibraryAggregator::collect_with_providers(
    const FetchOwnedFn& fetch_owned,
    const FetchPackageAppsFn& fetch_packages,
    const FetchAppsFn& fetch_apps,
    PICSCache* cache,
    const LibraryFetchOptions& options,
    const PageCallback& on_page,
    std::atomic<bool>& cancel_flag) {
    LibraryFetchResult res;
    if (cancel_flag.load(std::memory_order_acquire)) {
        res.error = RS_ERR_CANCELLED;
        res.detail_code = "cancelled";
        return res;
    }

    // 1. Owned games RPC (graceful fallback if unavailable)
    OwnedGamesSnapshot owned;
    if (fetch_owned) {
        owned = fetch_owned(cancel_flag);
    }
    if (cancel_flag.load(std::memory_order_acquire)) {
        res.error = RS_ERR_CANCELLED;
        res.detail_code = "cancelled";
        return res;
    }

    // 2. LicenseList + PackageEntitlements
    std::unordered_set<uint32_t> package_app_ids;
    std::unordered_set<uint32_t> entitled_ids;
    bool package_membership_complete = true;
    bool package_ok = false;
    if (fetch_packages) {
        package_ok = fetch_packages(
            package_app_ids, entitled_ids, package_membership_complete, cancel_flag);
    }
    if (cancel_flag.load(std::memory_order_acquire)) {
        res.error = RS_ERR_CANCELLED;
        res.detail_code = "cancelled";
        return res;
    }
    if (!package_ok) {
        package_membership_complete = false;
        if (!owned.available || owned.games.empty()) {
            res.error = RS_ERR_NETWORK;
            res.detail_code = "licenses_unavailable";
            return res;
        }
        package_app_ids.clear();
        entitled_ids.clear();
    }

    // 3. Union & bound check (<= 20000)
    std::set<uint32_t> all_ids(package_app_ids.begin(), package_app_ids.end());
    if (owned.available) {
        for (const auto& [aid, _] : owned.games) {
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
            AggregatedLibraryPage empty_page;
            empty_page.page.total_games = 0;
            empty_page.page.page_index = 0;
            empty_page.page.is_final_page = true;
            empty_page.page.license_membership_complete = package_membership_complete;
            empty_page.entitled_ids = entitled_ids;
            on_page(empty_page);
        }
        res.error = RS_OK;
        res.steam_eresult = static_cast<uint32_t>(core::EResult::OK);
        return res;
    }

    // 4. Chunked PICS enrichment (cache first, fetch misses in chunks of 50, write back to cache)
    constexpr size_t kPicsChunk = 50;
    const size_t page_limit = options.paged
        ? std::clamp<size_t>(options.page_size == 0 ? 50 : options.page_size, 1, 250)
        : ordered_ids.size();

    AggregatedLibraryPage accumulated;
    accumulated.page.total_games = total_games;
    accumulated.page.license_membership_complete = package_membership_complete;
    accumulated.entitled_ids = entitled_ids;
    if (!options.paged) {
        accumulated.page.games.reserve(ordered_ids.size());
        accumulated.size_overviews.reserve(ordered_ids.size());
    }

    uint32_t page_index = 0;
    AggregatedLibraryPage current_page;
    current_page.page.total_games = total_games;
    current_page.page.license_membership_complete = package_membership_complete;
    current_page.entitled_ids = entitled_ids;

    for (size_t offset = 0; offset < ordered_ids.size(); offset += kPicsChunk) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            res.error = RS_ERR_CANCELLED;
            res.detail_code = "cancelled";
            return res;
        }
        const size_t end = std::min(ordered_ids.size(), offset + kPicsChunk);
        std::vector<uint32_t> chunk_ids(
            ordered_ids.begin() + static_cast<std::ptrdiff_t>(offset),
            ordered_ids.begin() + static_cast<std::ptrdiff_t>(end));

        std::unordered_map<uint32_t, PICSAppRecord> chunk_apps;
        std::vector<uint32_t> cache_misses;
        cache_misses.reserve(chunk_ids.size());

        for (uint32_t aid : chunk_ids) {
            if (cache) {
                if (auto cached = cache->get_app(aid)) {
                    if (cached->kv.is_valid()) {
                        chunk_apps[aid] = std::move(*cached);
                        continue;
                    }
                }
            }
            cache_misses.push_back(aid);
        }

        if (!cache_misses.empty() && fetch_apps) {
            std::unordered_map<uint32_t, PICSAppRecord> fetched;
            if (fetch_apps(cache_misses, fetched, cancel_flag)) {
                for (auto& [aid, rec] : fetched) {
                    if (cache && rec.kv.is_valid()) {
                        cache->put_app(rec);
                    }
                    chunk_apps[aid] = std::move(rec);
                }
            } else if (cancel_flag.load(std::memory_order_acquire)) {
                res.error = RS_ERR_CANCELLED;
                res.detail_code = "cancelled";
                return res;
            }
        }

        for (uint32_t aid : chunk_ids) {
            const protocol::KeyValue* kv_ptr = nullptr;
            auto kv_it = chunk_apps.find(aid);
            if (kv_it != chunk_apps.end() && kv_it->second.kv.is_valid()) {
                kv_ptr = &kv_it->second.kv;
            }

            const OwnedGameEntry* owned_ptr = nullptr;
            auto owned_it = owned.games.find(aid);
            if (owned_it != owned.games.end()) {
                owned_ptr = &owned_it->second;
            }

            const bool pkg_member = package_app_ids.contains(aid);
            LibraryGameModel game = OwnedGames::build_game_model(
                aid, kv_ptr, owned_ptr, owned.available, pkg_member, package_membership_complete);
            content::PlatformOverview overview =
                content::InstallSizePlanner::build_overview(aid, kv_ptr);

            if (options.paged) {
                current_page.page.games.push_back(std::move(game));
                current_page.size_overviews.push_back(std::move(overview));

                const bool is_very_last = (end == ordered_ids.size()) && (aid == chunk_ids.back());
                if (current_page.page.games.size() >= page_limit || is_very_last) {
                    if (on_page) {
                        current_page.page.page_index = page_index++;
                        current_page.page.is_final_page = is_very_last;
                        on_page(current_page);
                    }
                    current_page.page.games.clear();
                    current_page.size_overviews.clear();
                }
            } else {
                accumulated.page.games.push_back(std::move(game));
                accumulated.size_overviews.push_back(std::move(overview));
            }
        }
    }

    if (!options.paged && on_page) {
        accumulated.page.page_index = 0;
        accumulated.page.is_final_page = true;
        on_page(accumulated);
    }

    res.error = RS_OK;
    res.steam_eresult = static_cast<uint32_t>(core::EResult::OK);
    return res;
}

LibraryFetchResult LibraryAggregator::collect(
    networking::SteamCMClient& cm_client,
    const licensing::LicenseList& license_list,
    PICSBasic& pics,
    PICSCache* cache,
    licensing::EntitlementCache* entitlement_cache,
    uint64_t session_epoch,
    const core::Logger* logger,
    const LibraryFetchOptions& options,
    const PageCallback& on_page,
    std::atomic<bool>& cancel_flag) {
    if (cancel_flag.load(std::memory_order_acquire)) {
        LibraryFetchResult r;
        r.error = RS_ERR_CANCELLED;
        r.detail_code = "cancelled";
        return r;
    }

    const uint64_t self_id = cm_client.steam_id();
    if (!cm_client.is_connected() || !core::is_valid_individual_steam_id(self_id)) {
        LibraryFetchResult r;
        r.error = RS_ERR_NOT_ONLINE;
        r.detail_code = "not_online";
        return r;
    }

    auto fetch_owned = [&](std::atomic<bool>& cancel) -> OwnedGamesSnapshot {
        return fetch_owned_games_online(cm_client, options.language, cancel);
    };

    auto fetch_packages = [&](
        std::unordered_set<uint32_t>& out_pkg_apps,
        std::unordered_set<uint32_t>& out_entitled,
        bool& out_complete,
        std::atomic<bool>& cancel) -> bool {
        auto ent = licensing::PackageEntitlements::fetch_entitlements(
            cm_client,
            license_list,
            pics,
            cache,
            entitlement_cache,
            session_epoch,
            logger,
            cancel,
            options.timeout);
        if (ent.error != RS_OK) {
            out_complete = false;
            return false;
        }
        out_pkg_apps = std::move(ent.app_ids);
        out_entitled = std::move(ent.entitled_ids);
        out_complete = true;
        return true;
    };

    auto fetch_apps = [&](
        const std::vector<uint32_t>& ids,
        std::unordered_map<uint32_t, PICSAppRecord>& out_apps,
        std::atomic<bool>& cancel) -> bool {
        PICSAccessTokens tokens;
        pics.fetch_access_tokens(cm_client, ids, {}, tokens, cancel, std::chrono::seconds(10));

        std::vector<PICSQuery> queries;
        queries.reserve(ids.size());
        for (uint32_t aid : ids) {
            auto it = tokens.app_tokens.find(aid);
            queries.push_back(PICSQuery{aid, it != tokens.app_tokens.end() ? it->second : 0u});
        }
        PICSProductInfoResult info;
        if (!pics.fetch_product_info(cm_client, queries, {}, info, cancel, std::chrono::seconds(15))) {
            return false;
        }
        out_apps = std::move(info.apps);
        return true;
    };

    return collect_with_providers(
        fetch_owned,
        fetch_packages,
        fetch_apps,
        cache,
        options,
        on_page,
        cancel_flag);
}

std::unique_ptr<AsyncLibraryTask> LibraryAggregator::collect_async(
    networking::SteamCMClient& cm_client,
    const licensing::LicenseList& license_list,
    PICSBasic& pics,
    PICSCache* cache,
    licensing::EntitlementCache* entitlement_cache,
    uint64_t session_epoch,
    const core::Logger* logger,
    const LibraryFetchOptions& options,
    PageCallback on_page,
    CompletionCallback on_complete) {
    auto task = std::make_unique<AsyncLibraryTask>();
    auto state = std::make_shared<AsyncLibraryTask::SharedState>();
    task->state_ = state;

    task->worker_ = std::thread(
        [&cm_client,
         &license_list,
         &pics,
         cache,
         entitlement_cache,
         session_epoch,
         logger,
         options,
         on_page = std::move(on_page),
         on_complete = std::move(on_complete),
         state]() {
            LibraryFetchResult r = collect(
                cm_client,
                license_list,
                pics,
                cache,
                entitlement_cache,
                session_epoch,
                logger,
                options,
                on_page,
                state->cancel_flag);
            state->result = r;
            state->done.store(true, std::memory_order_release);
            if (on_complete) {
                on_complete(r);
            }
        });

    return task;
}

std::unique_ptr<AsyncLibraryTask> LibraryAggregator::collect_async_with_providers(
    FetchOwnedFn fetch_owned,
    FetchPackageAppsFn fetch_packages,
    FetchAppsFn fetch_apps,
    PICSCache* cache,
    const LibraryFetchOptions& options,
    PageCallback on_page,
    CompletionCallback on_complete) {
    auto task = std::make_unique<AsyncLibraryTask>();
    auto state = std::make_shared<AsyncLibraryTask::SharedState>();
    task->state_ = state;

    task->worker_ = std::thread(
        [fetch_owned = std::move(fetch_owned),
         fetch_packages = std::move(fetch_packages),
         fetch_apps = std::move(fetch_apps),
         cache,
         options,
         on_page = std::move(on_page),
         on_complete = std::move(on_complete),
         state]() {
            LibraryFetchResult r = collect_with_providers(
                fetch_owned,
                fetch_packages,
                fetch_apps,
                cache,
                options,
                on_page,
                state->cancel_flag);
            state->result = r;
            state->done.store(true, std::memory_order_release);
            if (on_complete) {
                on_complete(r);
            }
        });

    return task;
}

} // namespace readysteam::library
