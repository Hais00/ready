// SPDX-License-Identifier: GPL-3.0-only
#include "ContentProvider/InstallSizePlanner.hpp"
#include "Core/StringUtils.hpp"

#include <cstdlib>
#include <cstring>

namespace readysteam::content {

namespace {

char* dup_cstr(std::string_view s) {
    char* p = static_cast<char*>(std::malloc(s.size() + 1));
    if (!p) {
        return nullptr;
    }
    if (!s.empty()) {
        std::memcpy(p, s.data(), s.size());
    }
    p[s.size()] = '\0';
    return p;
}

const char* dup_optional_cstr(std::string_view s) {
    if (s.empty()) {
        return nullptr;
    }
    return dup_cstr(s);
}

} // namespace

PlatformOverview InstallSizePlanner::build_overview(
    uint32_t app_id,
    const protocol::KeyValue* app_kv) {
    std::unordered_map<uint32_t, library::PICSAppRecord> apps;
    if (app_id != 0 && app_kv && app_kv->is_valid()) {
        library::PICSAppRecord rec;
        rec.app_id = app_id;
        rec.kv = *app_kv;
        apps.emplace(app_id, std::move(rec));
    }

    PlatformOverview ov;
    InstallPlanRequest win_req;
    win_req.app_id = app_id;
    win_req.platform = RS_PLATFORM_WINDOWS;
    ov.windows = DepotSelector::select(win_req, apps, nullptr, nullptr);

    InstallPlanRequest mac_req;
    mac_req.app_id = app_id;
    mac_req.platform = RS_PLATFORM_MACOS;
    ov.macos = DepotSelector::select(mac_req, apps, nullptr, nullptr);

    return ov;
}

InstallPlanModel InstallSizePlanner::build_overview_plan(
    const InstallPlanRequest& request,
    const std::unordered_map<uint32_t, library::PICSAppRecord>& apps,
    const std::unordered_set<rs_platform_t>* store_platforms) {
    return DepotSelector::select(request, apps, nullptr, store_platforms);
}

InstallPlanResult InstallSizePlanner::build_plan_with_verifier(
    const InstallPlanRequest& request,
    const std::unordered_map<uint32_t, library::PICSAppRecord>& apps,
    const std::unordered_set<uint32_t>* entitled_depots,
    bool verify_depot_keys,
    const DepotKeyVerifyFn& verify_keys,
    std::atomic<bool>& cancel_flag,
    const std::unordered_set<rs_platform_t>* store_platforms) {
    InstallPlanResult res;
    if (cancel_flag.load(std::memory_order_acquire)) {
        res.error = RS_ERR_CANCELLED;
        res.detail_code = "cancelled";
        return res;
    }

    res.plan = DepotSelector::select(request, apps, entitled_depots, store_platforms);
    if (!res.plan.available) {
        res.error = RS_OK; // Plan itself reports status="unavailable" + reason
        res.detail_code = res.plan.reason;
        return res;
    }

    if (!verify_depot_keys) {
        res.error = RS_OK;
        res.detail_code = res.plan.reason;
        return res;
    }

    if (!verify_keys) {
        res.error = RS_ERR_INTERNAL;
        res.detail_code = "missing_key_verifier";
        res.plan.verified = false;
        res.plan.available = false;
        res.plan.status = "unavailable";
        res.plan.reason = "depot_key_verification_unavailable";
        return res;
    }

    std::vector<licensing::DepotVerifyQuery> queries;
    queries.reserve(res.plan.depots.size());
    for (const auto& d : res.plan.depots) {
        queries.push_back(licensing::DepotVerifyQuery{d.depot_id, d.source_app_id});
    }

    rs_error_t key_err = RS_OK;
    std::string key_reason;
    if (!verify_keys(queries, cancel_flag, key_err, key_reason)) {
        res.error = key_err != RS_OK ? key_err : RS_ERR_NOT_AUTHORIZED;
        res.detail_code = key_reason.empty() ? "depot_key_denied" : key_reason;
        res.plan.verified = false;
        res.plan.available = false;
        res.plan.status = "unavailable";
        res.plan.reason = res.detail_code;
        return res;
    }

    res.plan.verified = true;
    res.plan.reason.clear();
    res.plan.required_bytes = res.plan.installed_bytes;
    res.plan.has_required_bytes = res.plan.has_installed_bytes;
    res.error = RS_OK;
    res.detail_code.clear();
    return res;
}

InstallPlanResult InstallSizePlanner::fetch_overview(
    networking::SteamCMClient& cm_client,
    library::PICSBasic& pics,
    library::PICSCache* cache,
    const InstallPlanRequest& request,
    const core::Logger* logger,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout) {
    InstallPlanResult res;
    if (cancel_flag.load(std::memory_order_acquire)) {
        res.error = RS_ERR_CANCELLED;
        res.detail_code = "cancelled";
        return res;
    }

    std::string invalid_reason;
    if (!DepotSelector::validate_request(request, invalid_reason)) {
        res.plan = DepotSelector::select(request, {}, nullptr, nullptr);
        res.error = RS_ERR_INVALID_ARG;
        res.detail_code = invalid_reason;
        return res;
    }

    std::unordered_map<uint32_t, library::PICSAppRecord> apps;
    if (!licensing::PackageEntitlements::fetch_apps_with_shared(
            cm_client, pics, cache, {request.app_id}, apps, cancel_flag, timeout)) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            res.error = RS_ERR_CANCELLED;
            res.detail_code = "cancelled";
            return res;
        }
        if (logger) {
            logger->warn("InstallSizePlanner", "Overview PICS lookup failed for app " + std::to_string(request.app_id));
        }
    }

    res.plan = build_overview_plan(request, apps);
    res.error = RS_OK;
    res.detail_code = res.plan.reason;
    return res;
}

InstallPlanResult InstallSizePlanner::build_install_plan(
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
    std::chrono::milliseconds timeout) {
    InstallPlanResult res;
    if (cancel_flag.load(std::memory_order_acquire)) {
        res.error = RS_ERR_CANCELLED;
        res.detail_code = "cancelled";
        return res;
    }

    std::string invalid_reason;
    if (!DepotSelector::validate_request(request, invalid_reason)) {
        res.plan = DepotSelector::select(request, {}, nullptr, nullptr);
        res.error = RS_ERR_INVALID_ARG;
        res.detail_code = invalid_reason;
        return res;
    }

    if (!cm_client.is_connected()) {
        res.error = RS_ERR_NOT_ONLINE;
        res.detail_code = "not_online";
        res.plan = DepotSelector::select(request, {}, nullptr, nullptr);
        return res;
    }

    const auto ent = licensing::PackageEntitlements::fetch_entitlements(
        cm_client,
        license_list,
        pics,
        cache,
        entitlement_cache,
        session_epoch,
        logger,
        cancel_flag,
        timeout);

    if (ent.error != RS_OK) {
        res.error = ent.error;
        res.detail_code = ent.reason;
        res.plan = DepotSelector::select(request, {}, nullptr, nullptr);
        res.plan.reason = ent.reason.empty() ? "licenses_unavailable" : ent.reason;
        return res;
    }

    std::unordered_map<uint32_t, library::PICSAppRecord> apps;
    if (!licensing::PackageEntitlements::fetch_apps_with_shared(
            cm_client, pics, cache, {request.app_id}, apps, cancel_flag, timeout)) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            res.error = RS_ERR_CANCELLED;
            res.detail_code = "cancelled";
            return res;
        }
        res.error = RS_ERR_NETWORK;
        res.detail_code = "metadata_unavailable";
        res.plan = DepotSelector::select(request, {}, &ent.entitled_ids, nullptr);
        return res;
    }

    auto verify_fn = [&](const std::vector<licensing::DepotVerifyQuery>& depots,
                         std::atomic<bool>& cancel,
                         rs_error_t& out_err,
                         std::string& out_reason) -> bool {
        return licensing::DepotKeys::verify_depot_keys(
            cm_client, depots, logger, cancel, out_err, out_reason, timeout);
    };

    return build_plan_with_verifier(
        request,
        apps,
        &ent.entitled_ids,
        verify_depot_keys,
        verify_fn,
        cancel_flag,
        nullptr);
}

rs_install_plan_t* InstallSizePlanner::allocate_c_install_plan(const InstallPlanModel& model) {
    auto* plan = static_cast<rs_install_plan_t*>(std::calloc(1, sizeof(rs_install_plan_t)));
    if (!plan) {
        return nullptr;
    }
    plan->header = RS_STRUCT_HEADER_INIT(rs_install_plan_t);
    plan->app_id = model.app_id;
    plan->platform = model.platform;
    core::copy_bounded(plan->branch, model.branch);
    core::copy_bounded(plan->language, model.language);
    core::copy_bounded(plan->architecture, model.architecture);
    plan->download_bytes = model.download_bytes;
    plan->installed_bytes = model.installed_bytes;
    plan->required_bytes = model.required_bytes;
    plan->has_download_bytes = model.has_download_bytes;
    plan->has_installed_bytes = model.has_installed_bytes;
    plan->has_required_bytes = model.has_required_bytes;
    plan->verified = model.verified;
    plan->available = model.available;
    plan->launch_metadata_available = model.launch_metadata_available;
    core::copy_bounded(plan->status, model.status);
    core::copy_bounded(plan->reason, model.reason);
    core::copy_bounded(plan->fingerprint_sha256, model.fingerprint_sha256);

    if (!model.depots.empty()) {
        plan->depots = static_cast<rs_selected_depot_t*>(
            std::calloc(model.depots.size(), sizeof(rs_selected_depot_t)));
        if (!plan->depots) {
            free_c_install_plan(plan);
            return nullptr;
        }
        plan->depot_count = static_cast<uint32_t>(model.depots.size());
        for (size_t i = 0; i < model.depots.size(); ++i) {
            plan->depots[i].depot_id = model.depots[i].depot_id;
            plan->depots[i].source_app_id = model.depots[i].source_app_id;
            plan->depots[i].manifest_id = model.depots[i].manifest_id;
            plan->depots[i].download_bytes = model.depots[i].download_bytes;
            plan->depots[i].installed_bytes = model.depots[i].installed_bytes;
        }
    }

    if (!model.launch_entries.empty()) {
        plan->launch_entries = static_cast<rs_launch_entry_t*>(
            std::calloc(model.launch_entries.size(), sizeof(rs_launch_entry_t)));
        if (!plan->launch_entries) {
            free_c_install_plan(plan);
            return nullptr;
        }
        plan->launch_count = static_cast<uint32_t>(model.launch_entries.size());
        for (size_t i = 0; i < model.launch_entries.size(); ++i) {
            const auto& src = model.launch_entries[i];
            auto& dst = plan->launch_entries[i];
            dst.executable = dup_optional_cstr(src.executable);
            dst.arguments = dup_optional_cstr(src.arguments);
            dst.working_dir = dup_optional_cstr(src.working_dir);
            dst.launch_type = dup_optional_cstr(src.launch_type);
            dst.description = dup_optional_cstr(src.description);
            dst.os_list = dup_optional_cstr(src.os_list);
            dst.os_arch = dup_optional_cstr(src.os_arch);
        }
    }

    return plan;
}

void InstallSizePlanner::free_c_install_plan(rs_install_plan_t* plan) noexcept {
    if (!plan) {
        return;
    }
    std::free(plan->depots);
    if (plan->launch_entries) {
        for (uint32_t i = 0; i < plan->launch_count; ++i) {
            auto& le = plan->launch_entries[i];
            std::free(const_cast<char*>(le.executable));
            std::free(const_cast<char*>(le.arguments));
            std::free(const_cast<char*>(le.working_dir));
            std::free(const_cast<char*>(le.launch_type));
            std::free(const_cast<char*>(le.description));
            std::free(const_cast<char*>(le.os_list));
            std::free(const_cast<char*>(le.os_arch));
        }
        std::free(plan->launch_entries);
    }
    std::free(plan);
}

} // namespace readysteam::content
