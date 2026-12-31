// SPDX-License-Identifier: GPL-3.0-only
#include "Licensing/PackageEntitlements.hpp"
#include "Core/StringUtils.hpp"

#include <algorithm>
#include <charconv>

namespace readysteam::licensing {

namespace {

bool parse_strict_uint32(std::string_view text, uint32_t& out) noexcept {
    if (text.empty()) {
        return false;
    }
    const auto* b = text.data();
    const auto* e = b + text.size();
    auto [ptr, ec] = std::from_chars(b, e, out);
    return ec == std::errc{} && ptr == e;
}

bool parse_kv_bool(const protocol::KeyValue& kv) noexcept {
    if (!kv.is_valid() || !kv.has_value) {
        return false;
    }
    return kv.value == "1" || core::ascii_iequals(kv.value, "true");
}

PackageExtendedFlags extract_extended_flags(uint32_t pkg_id, const protocol::KeyValue& pkg_kv) {
    PackageExtendedFlags flags;
    flags.package_id = pkg_id;
    const auto& ext = pkg_kv["extended"];
    if (!ext.is_valid()) {
        return flags;
    }
    flags.free_weekend = parse_kv_bool(ext["freeweekend"]);
    flags.exclude_from_sharing = parse_kv_bool(ext["excludefromsharing"]);
    flags.allow_cross_region_trading = parse_kv_bool(ext["allowcrossregiontradingandgifting"]);
    flags.territory_code = ext["territorycode"].as_string();
    for (const auto& child : ext.children) {
        if (child.has_value) {
            flags.raw_flags[core::ascii_tolower(child.name)] = child.value;
        }
    }
    return flags;
}

} // namespace

std::optional<std::unordered_set<uint32_t>> EntitlementCache::get(
    uint64_t session_epoch,
    uint64_t steam_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!valid_ || session_epoch == 0 || steam_id == 0 ||
        session_epoch_ != session_epoch || steam_id_ != steam_id) {
        return std::nullopt;
    }
    return entitled_ids_;
}

bool EntitlementCache::get_full(
    uint64_t session_epoch,
    uint64_t steam_id,
    std::unordered_set<uint32_t>& out_entitled_ids,
    std::unordered_set<uint32_t>& out_app_ids) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!valid_ || session_epoch == 0 || steam_id == 0 ||
        session_epoch_ != session_epoch || steam_id_ != steam_id) {
        return false;
    }
    out_entitled_ids = entitled_ids_;
    out_app_ids = app_ids_;
    return true;
}

void EntitlementCache::store(
    uint64_t session_epoch,
    uint64_t steam_id,
    const std::unordered_set<uint32_t>& ids,
    const std::unordered_set<uint32_t>& app_ids) {
    if (session_epoch == 0 || steam_id == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    session_epoch_ = session_epoch;
    steam_id_ = steam_id;
    entitled_ids_ = ids;
    app_ids_ = app_ids;
    valid_ = true;
}

void EntitlementCache::invalidate() {
    std::lock_guard<std::mutex> lock(mutex_);
    session_epoch_ = 0;
    steam_id_ = 0;
    valid_ = false;
    entitled_ids_.clear();
    app_ids_.clear();
}

PackageEntitlementResult PackageEntitlements::resolve_package_entitlements(
    const std::vector<uint32_t>& requested_package_ids,
    const std::unordered_map<uint32_t, library::PICSPackageRecord>& packages) {
    PackageEntitlementResult res;
    std::unordered_set<uint32_t> seen_packages;
    seen_packages.reserve(requested_package_ids.size());

    for (uint32_t pkg_id : requested_package_ids) {
        if (!seen_packages.insert(pkg_id).second) {
            continue;
        }
        auto it = packages.find(pkg_id);
        if (it == packages.end() || !it->second.kv.is_valid()) {
            res.error = RS_ERR_NOT_FOUND;
            res.reason = "ownership_package_missing";
            res.entitled_ids.clear();
            res.app_ids.clear();
            res.depot_ids.clear();
            res.extended.clear();
            return res;
        }

        const auto& kv = it->second.kv;
        for (const auto& child : kv["appids"].children) {
            uint32_t id = 0;
            if (!child.has_value || !parse_strict_uint32(child.value, id)) {
                res.error = RS_ERR_PROTOCOL;
                res.reason = "ownership_package_invalid_id";
                res.entitled_ids.clear();
                res.app_ids.clear();
                res.depot_ids.clear();
                res.extended.clear();
                return res;
            }
            if (id > 0) {
                res.entitled_ids.insert(id);
                res.app_ids.insert(id);
            }
        }

        for (const auto& child : kv["depotids"].children) {
            uint32_t id = 0;
            if (!child.has_value || !parse_strict_uint32(child.value, id)) {
                res.error = RS_ERR_PROTOCOL;
                res.reason = "ownership_package_invalid_id";
                res.entitled_ids.clear();
                res.app_ids.clear();
                res.depot_ids.clear();
                res.extended.clear();
                return res;
            }
            if (id > 0) {
                res.entitled_ids.insert(id);
                res.depot_ids.insert(id);
            }
        }

        res.extended.emplace(pkg_id, extract_extended_flags(pkg_id, kv));
    }

    res.error = RS_OK;
    res.reason.clear();
    return res;
}

std::vector<uint32_t> PackageEntitlements::collect_shared_depot_parents(
    const std::unordered_map<uint32_t, library::PICSAppRecord>& apps,
    const std::unordered_set<uint32_t>& already_requested,
    size_t max_total_apps) {
    std::vector<uint32_t> parents;
    std::unordered_set<uint32_t> seen_parents;

    for (const auto& [app_id, rec] : apps) {
        (void)app_id;
        if (!rec.kv.is_valid()) {
            continue;
        }
        const auto& depots = rec.kv["depots"];
        if (!depots.is_valid()) {
            continue;
        }
        for (const auto& depot : depots.children) {
            const auto& from_app = depot["depotfromapp"];
            if (!from_app.is_valid() || !from_app.has_value) {
                continue;
            }
            uint32_t parent_id = 0;
            if (!parse_strict_uint32(from_app.value, parent_id) || parent_id == 0) {
                continue;
            }
            if (already_requested.contains(parent_id)) {
                continue;
            }
            if (seen_parents.insert(parent_id).second) {
                parents.push_back(parent_id);
                if (already_requested.size() + parents.size() > max_total_apps) {
                    return {};
                }
            }
        }
    }

    std::sort(parents.begin(), parents.end());
    return parents;
}

bool PackageEntitlements::resolve_with_shared_apps(
    const std::vector<uint32_t>& initial_app_ids,
    const FetchAppsFn& fetch_apps,
    std::unordered_map<uint32_t, library::PICSAppRecord>& out_apps,
    std::atomic<bool>& cancel_flag) {
    out_apps.clear();
    if (initial_app_ids.empty()) {
        return true;
    }
    if (!fetch_apps || cancel_flag.load(std::memory_order_acquire)) {
        return false;
    }

    if (!fetch_apps(initial_app_ids, out_apps, cancel_flag)) {
        return false;
    }

    std::unordered_set<uint32_t> requested(initial_app_ids.begin(), initial_app_ids.end());

    for (size_t depth = 0; depth < kMaxSharedDepth; ++depth) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            return false;
        }
        std::vector<uint32_t> parents =
            collect_shared_depot_parents(out_apps, requested, kMaxSharedTotalApps);
        if (parents.empty() || requested.size() + parents.size() > kMaxSharedTotalApps) {
            break;
        }
        requested.insert(parents.begin(), parents.end());
        std::unordered_map<uint32_t, library::PICSAppRecord> extra;
        if (!fetch_apps(parents, extra, cancel_flag)) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                return false;
            }
            // Keep useful original app metadata on a parent lookup failure.
            break;
        }
        for (uint32_t parent : parents) {
            auto it = extra.find(parent);
            if (it != extra.end()) {
                out_apps[parent] = std::move(it->second);
            }
        }
    }

    return !cancel_flag.load(std::memory_order_acquire);
}

PackageEntitlementResult PackageEntitlements::fetch_entitlements(
    networking::SteamCMClient& cm_client,
    const LicenseList& license_list,
    library::PICSBasic& pics,
    library::PICSCache* cache,
    EntitlementCache* entitlement_cache,
    uint64_t session_epoch,
    const core::Logger* logger,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout) {
    PackageEntitlementResult res;
    if (cancel_flag.load(std::memory_order_acquire)) {
        res.error = RS_ERR_CANCELLED;
        res.reason = "cancelled";
        return res;
    }

    const uint64_t self_id = cm_client.steam_id();
    if (!cm_client.is_connected() || !core::is_valid_individual_steam_id(self_id)) {
        res.error = RS_ERR_NOT_ONLINE;
        res.reason = "not_online";
        return res;
    }

    if (entitlement_cache) {
        std::unordered_set<uint32_t> cached_entitled;
        std::unordered_set<uint32_t> cached_apps;
        if (entitlement_cache->get_full(session_epoch, self_id, cached_entitled, cached_apps)) {
            res.error = RS_OK;
            res.entitled_ids = std::move(cached_entitled);
            res.app_ids = std::move(cached_apps);
            return res;
        }
    }

    core::EResult license_er = core::EResult::Invalid;
    std::vector<LicenseEntry> licenses;
    if (!license_list.wait_ready(
            std::min(timeout, std::chrono::milliseconds(10000)),
            cancel_flag,
            license_er,
            licenses)) {
        res.error = cancel_flag.load(std::memory_order_acquire) ? RS_ERR_CANCELLED : RS_ERR_TIMEOUT;
        res.reason = cancel_flag.load(std::memory_order_acquire) ? "cancelled" : "licenses_unavailable";
        return res;
    }
    if (license_er != core::EResult::OK) {
        res.error = core::map_eresult_to_rs_error(license_er);
        res.reason = "licenses_unavailable";
        return res;
    }

    std::unordered_map<uint32_t, library::PICSPackageRecord> all_packages;
    std::vector<uint32_t> all_pkg_ids;
    all_pkg_ids.reserve(licenses.size());

    for (size_t offset = 0; offset < licenses.size(); offset += kPackageChunkSize) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            res.error = RS_ERR_CANCELLED;
            res.reason = "cancelled";
            return res;
        }
        const size_t end = std::min(licenses.size(), offset + kPackageChunkSize);
        std::vector<LicenseEntry> to_fetch;
        for (size_t i = offset; i < end; ++i) {
            const auto& lic = licenses[i];
            all_pkg_ids.push_back(lic.package_id);
            if (cache) {
                const uint32_t expected_cn = lic.change_number > 0
                    ? static_cast<uint32_t>(lic.change_number)
                    : 0u;
                if (auto cached_pkg = cache->get_package(lic.package_id, expected_cn)) {
                    if (cached_pkg->kv.is_valid()) {
                        all_packages[lic.package_id] = std::move(*cached_pkg);
                        continue;
                    }
                }
            }
            to_fetch.push_back(lic);
        }

        if (to_fetch.empty()) {
            continue;
        }

        std::vector<uint32_t> missing_tokens;
        for (const auto& lic : to_fetch) {
            if (lic.access_token == 0) {
                missing_tokens.push_back(lic.package_id);
            }
        }
        library::PICSAccessTokens tokens;
        if (!missing_tokens.empty()) {
            pics.fetch_access_tokens(
                cm_client, {}, missing_tokens, tokens, cancel_flag, std::chrono::seconds(10));
        }

        std::vector<library::PICSQuery> queries;
        queries.reserve(to_fetch.size());
        for (const auto& lic : to_fetch) {
            uint64_t tok = lic.access_token;
            if (tok == 0) {
                auto it = tokens.package_tokens.find(lic.package_id);
                if (it != tokens.package_tokens.end()) {
                    tok = it->second;
                }
            }
            queries.push_back(library::PICSQuery{lic.package_id, tok});
        }

        library::PICSProductInfoResult pkg_info;
        if (!pics.fetch_product_info(
                cm_client, {}, queries, pkg_info, cancel_flag, std::chrono::seconds(15))) {
            if (logger) {
                logger->warn("PackageEntitlements", "Failed to fetch PICS package info chunk");
            }
            res.error = cancel_flag.load(std::memory_order_acquire) ? RS_ERR_CANCELLED : RS_ERR_NETWORK;
            res.reason = cancel_flag.load(std::memory_order_acquire) ? "cancelled" : "ownership_package_missing";
            return res;
        }

        for (auto& [pkg_id, rec] : pkg_info.packages) {
            if (cache && rec.kv.is_valid()) {
                cache->put_package(rec);
            }
            all_packages[pkg_id] = std::move(rec);
        }
    }

    res = resolve_package_entitlements(all_pkg_ids, all_packages);
    if (res.error == RS_OK && entitlement_cache) {
        entitlement_cache->store(session_epoch, self_id, res.entitled_ids, res.app_ids);
    }
    return res;
}

bool PackageEntitlements::fetch_apps_with_shared(
    networking::SteamCMClient& cm_client,
    library::PICSBasic& pics,
    library::PICSCache* cache,
    const std::vector<uint32_t>& initial_app_ids,
    std::unordered_map<uint32_t, library::PICSAppRecord>& out_apps,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout) {
    auto fetch_fn = [&](const std::vector<uint32_t>& ids,
                        std::unordered_map<uint32_t, library::PICSAppRecord>& out,
                        std::atomic<bool>& cancel) -> bool {
        std::vector<uint32_t> misses;
        misses.reserve(ids.size());
        for (uint32_t id : ids) {
            if (id == 0) {
                continue;
            }
            if (cache) {
                if (auto cached = cache->get_app(id)) {
                    if (cached->kv.is_valid()) {
                        out[id] = std::move(*cached);
                        continue;
                    }
                }
            }
            misses.push_back(id);
        }
        if (misses.empty()) {
            return true;
        }
        if (!cm_client.is_connected()) {
            return false;
        }
        constexpr size_t kAppChunk = 50;
        for (size_t offset = 0; offset < misses.size(); offset += kAppChunk) {
            if (cancel.load(std::memory_order_acquire)) {
                return false;
            }
            const size_t end = std::min(misses.size(), offset + kAppChunk);
            std::vector<uint32_t> chunk(
                misses.begin() + static_cast<std::ptrdiff_t>(offset),
                misses.begin() + static_cast<std::ptrdiff_t>(end));

            library::PICSAccessTokens tokens;
            pics.fetch_access_tokens(cm_client, chunk, {}, tokens, cancel, std::chrono::seconds(10));

            std::vector<library::PICSQuery> queries;
            queries.reserve(chunk.size());
            for (uint32_t aid : chunk) {
                auto it = tokens.app_tokens.find(aid);
                queries.push_back(library::PICSQuery{aid, it != tokens.app_tokens.end() ? it->second : 0u});
            }

            library::PICSProductInfoResult info;
            if (!pics.fetch_product_info(cm_client, queries, {}, info, cancel, timeout)) {
                return false;
            }
            for (auto& [aid, rec] : info.apps) {
                if (cache && rec.kv.is_valid()) {
                    cache->put_app(rec);
                }
                out[aid] = std::move(rec);
            }
        }
        return true;
    };

    return resolve_with_shared_apps(initial_app_ids, fetch_fn, out_apps, cancel_flag);
}

} // namespace readysteam::licensing
