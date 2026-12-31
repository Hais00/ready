// SPDX-License-Identifier: GPL-3.0-only
#include "ContentProvider/DepotSelector.hpp"
#include "Core/Crypto.hpp"
#include "Core/StringUtils.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <limits>

namespace readysteam::content {

namespace {

const std::vector<std::string>& default_assumptions() {
    static const std::vector<std::string> kAssumptions = {
        "Compressed depot payload, not wire bytes or resume delta",
        "Sum of uncompressed depot payload; overlaps and filesystem overhead are not measured",
        "Cache/staging/peak disk usage is not known",
    };
    return kAssumptions;
}

bool parse_strict_uint32(std::string_view s, uint32_t& out) noexcept {
    if (s.empty()) {
        return false;
    }
    const auto* b = s.data();
    const auto* e = b + s.size();
    auto [ptr, ec] = std::from_chars(b, e, out);
    return ec == std::errc{} && ptr == e;
}

bool parse_strict_uint64(std::string_view s, uint64_t& out) noexcept {
    if (s.empty()) {
        return false;
    }
    const auto* b = s.data();
    const auto* e = b + s.size();
    auto [ptr, ec] = std::from_chars(b, e, out);
    return ec == std::errc{} && ptr == e;
}

bool is_kv_true(const protocol::KeyValue& kv) noexcept {
    if (!kv.is_valid() || !kv.has_value) {
        return false;
    }
    return kv.value == "1" || core::ascii_iequals(kv.value, "true");
}

bool is_valid_token(std::string_view s, size_t max_len, bool allow_digits) noexcept {
    if (s.empty() || s.size() > max_len) {
        return false;
    }
    for (unsigned char ch : s) {
        const bool ok = allow_digits
            ? (std::isalnum(ch) != 0 || ch == '_' || ch == '-')
            : (std::isalpha(ch) != 0 || ch == '_' || ch == '-');
        if (!ok) {
            return false;
        }
    }
    return true;
}

void collect_platforms_from_oslist(std::string_view os_list, std::unordered_set<rs_platform_t>& out) {
    size_t pos = 0;
    while (pos < os_list.size()) {
        size_t comma = os_list.find(',', pos);
        if (comma == std::string_view::npos) {
            comma = os_list.size();
        }
        const std::string token = core::ascii_tolower(core::trim(os_list.substr(pos, comma - pos)));
        if (token == "windows") {
            out.insert(RS_PLATFORM_WINDOWS);
        } else if (token == "macos" || token == "mac" || token == "osx") {
            out.insert(RS_PLATFORM_MACOS);
        } else if (token == "linux") {
            out.insert(RS_PLATFORM_LINUX);
        }
        pos = comma + 1;
    }
}

bool oslist_contains(std::string_view os_list, std::string_view target_os) {
    size_t pos = 0;
    while (pos < os_list.size()) {
        size_t comma = os_list.find(',', pos);
        if (comma == std::string_view::npos) {
            comma = os_list.size();
        }
        const std::string token = core::ascii_tolower(core::trim(os_list.substr(pos, comma - pos)));
        if (token == target_os) {
            return true;
        }
        pos = comma + 1;
    }
    return false;
}

std::string_view target_depot_os_token(rs_platform_t platform) noexcept {
    switch (platform) {
        case RS_PLATFORM_WINDOWS: return "windows";
        case RS_PLATFORM_MACOS: return "macos";
        case RS_PLATFORM_LINUX: return "linux";
        default: return "";
    }
}

InstallPlanModel make_unavailable(
    const InstallPlanRequest& req,
    std::string_view norm_lang,
    std::string_view reason,
    std::vector<library::LaunchEntryModel> launch_entries = {},
    bool launch_available = false) {
    InstallPlanModel plan;
    plan.app_id = req.app_id;
    plan.platform = req.platform;
    plan.platform_name = DepotSelector::platform_to_string(req.platform);
    plan.branch = req.branch.empty() ? std::string("public") : req.branch;
    plan.language = norm_lang.empty() ? std::string("english") : std::string(norm_lang);
    plan.architecture = req.architecture.empty() ? std::string("64") : req.architecture;
    plan.verified = false;
    plan.available = false;
    plan.launch_metadata_available = launch_available;
    plan.launch_entries = std::move(launch_entries);
    plan.status = "unavailable";
    plan.reason = std::string(reason);
    plan.assumptions = default_assumptions();
    plan.fingerprint_sha256 = DepotSelector::compute_fingerprint(
        plan.app_id,
        plan.platform_name,
        plan.branch,
        plan.language,
        plan.architecture,
        plan.depots);
    return plan;
}

} // namespace

std::string DepotSelector::platform_to_string(rs_platform_t platform) {
    switch (platform) {
        case RS_PLATFORM_WINDOWS: return "windows";
        case RS_PLATFORM_MACOS: return "macOS";
        case RS_PLATFORM_LINUX: return "linux";
        default: return "unknown";
    }
}

rs_platform_t DepotSelector::string_to_platform(std::string_view name) noexcept {
    const std::string lower = core::ascii_tolower(core::trim(name));
    if (lower == "windows") return RS_PLATFORM_WINDOWS;
    if (lower == "macos" || lower == "mac" || lower == "osx") return RS_PLATFORM_MACOS;
    if (lower == "linux") return RS_PLATFORM_LINUX;
    return RS_PLATFORM_UNKNOWN;
}

bool DepotSelector::validate_request(const InstallPlanRequest& req, std::string& out_reason) {
    out_reason.clear();
    if (req.app_id == 0) {
        out_reason = "invalid_app_id";
        return false;
    }
    if (!is_valid_token(req.branch, 64, true)) {
        out_reason = "branch_not_supported";
        return false;
    }
    if (!is_valid_token(req.language, 32, false)) {
        out_reason = "language_not_supported";
        return false;
    }
    if (!is_valid_token(req.architecture, 16, true)) {
        out_reason = "architecture_not_supported";
        return false;
    }
    if (req.mode == SelectionMode::ReadyDownloadV1) {
        if (req.platform != RS_PLATFORM_WINDOWS && req.platform != RS_PLATFORM_MACOS) {
            out_reason = "platform_unavailable";
            return false;
        }
        if (req.architecture != "64") {
            out_reason = "architecture_not_supported";
            return false;
        }
        if (req.branch != "public") {
            out_reason = "branch_not_supported";
            return false;
        }
        if (core::ascii_tolower(req.language) != "english") {
            out_reason = "language_not_supported";
            return false;
        }
    } else {
        if (req.platform != RS_PLATFORM_WINDOWS &&
            req.platform != RS_PLATFORM_MACOS &&
            req.platform != RS_PLATFORM_LINUX) {
            out_reason = "platform_unavailable";
            return false;
        }
    }
    return true;
}

std::vector<library::LaunchEntryModel> DepotSelector::extract_launch_entries(const protocol::KeyValue& app_kv) {
    std::vector<library::LaunchEntryModel> entries;
    if (!app_kv.is_valid()) {
        return entries;
    }
    const auto& launch = app_kv["config"]["launch"];
    if (!launch.is_valid()) {
        return entries;
    }
    entries.reserve(launch.children.size());
    for (const auto& k : launch.children) {
        library::LaunchEntryModel entry;
        entry.executable = k["executable"].as_string();
        entry.arguments = k["arguments"].as_string();
        entry.working_dir = k["workingdir"].as_string();
        entry.launch_type = k["type"].as_string();
        entry.description = k["description"].as_string();
        entry.os_list = k["config"]["oslist"].as_string();
        entry.os_arch = k["config"]["osarch"].as_string();
        entries.push_back(std::move(entry));
    }
    return entries;
}

std::unordered_set<rs_platform_t> DepotSelector::extract_pics_platforms(const protocol::KeyValue& app_kv) {
    std::unordered_set<rs_platform_t> out;
    if (!app_kv.is_valid()) {
        return out;
    }
    collect_platforms_from_oslist(app_kv["common"]["oslist"].as_string(), out);
    collect_platforms_from_oslist(app_kv["extended"]["validoslist"].as_string(), out);
    for (const auto& launch : app_kv["config"]["launch"].children) {
        collect_platforms_from_oslist(launch["config"]["oslist"].as_string(), out);
        collect_platforms_from_oslist(launch["oslist"].as_string(), out);
    }
    for (const auto& depot : app_kv["depots"].children) {
        collect_platforms_from_oslist(depot["config"]["oslist"].as_string(), out);
    }
    return out;
}

std::string DepotSelector::compute_fingerprint(
    uint32_t app_id,
    std::string_view platform_name,
    std::string_view branch,
    std::string_view language,
    std::string_view architecture,
    const std::vector<SelectedDepot>& depots) {
    std::vector<SelectedDepot> sorted = depots;
    std::sort(sorted.begin(), sorted.end(), [](const SelectedDepot& a, const SelectedDepot& b) {
        return a.depot_id < b.depot_id;
    });

    // ordered_json preserves exact insertion key order matching steam_install_plan.py and SteamInstallSizes.cs:
    // {"AppID":...,"Platform":"...","Branch":"...","Language":"...","Architecture":"...","depots":[...]}
    nlohmann::ordered_json depots_json = nlohmann::ordered_json::array();
    for (const auto& d : sorted) {
        nlohmann::ordered_json dj;
        dj["DepotID"] = d.depot_id;
        dj["SourceAppID"] = d.source_app_id;
        dj["ManifestID"] = d.manifest_id;
        dj["DownloadBytes"] = d.download_bytes;
        dj["InstalledBytes"] = d.installed_bytes;
        depots_json.push_back(std::move(dj));
    }

    nlohmann::ordered_json root;
    root["AppID"] = app_id;
    root["Platform"] = platform_name;
    root["Branch"] = branch;
    root["Language"] = language;
    root["Architecture"] = architecture;
    root["depots"] = std::move(depots_json);

    const std::string serialized = root.dump(-1, ' ', false, nlohmann::json::error_handler_t::strict);
    std::array<uint8_t, 32> digest{};
    core::sha256(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(serialized.data()), serialized.size()),
        digest);
    return core::hex_encode(digest, false);
}

InstallPlanModel DepotSelector::select(
    const InstallPlanRequest& request,
    const std::unordered_map<uint32_t, library::PICSAppRecord>& apps,
    const std::unordered_set<uint32_t>* entitled_depots,
    const std::unordered_set<rs_platform_t>* store_platforms) {
    const std::string norm_lang = core::ascii_tolower(request.language);

    std::string invalid_reason;
    if (!validate_request(request, invalid_reason)) {
        return make_unavailable(request, norm_lang, invalid_reason);
    }

    auto app_it = apps.find(request.app_id);
    if (app_it == apps.end() || app_it->second.kv.children.empty()) {
        return make_unavailable(request, norm_lang, "metadata_unavailable");
    }

    const protocol::KeyValue& app_kv = app_it->second.kv;
    std::vector<library::LaunchEntryModel> launch_entries = extract_launch_entries(app_kv);

    const auto available_platforms = extract_pics_platforms(app_kv);
    const bool in_pics = available_platforms.contains(request.platform);
    const bool in_store_fallback = available_platforms.empty() &&
        store_platforms && store_platforms->contains(request.platform);
    if (!in_pics && !in_store_fallback) {
        return make_unavailable(
            request, norm_lang, "platform_unavailable", std::move(launch_entries), true);
    }

    const auto& depots_node = app_kv["depots"];
    std::vector<std::pair<uint32_t, const protocol::KeyValue*>> candidate_depots;
    for (const auto& child : depots_node.children) {
        uint32_t depot_id = 0;
        if (parse_strict_uint32(child.name, depot_id) && depot_id > 0 && !child.children.empty()) {
            candidate_depots.emplace_back(depot_id, &child);
        }
    }
    if (candidate_depots.size() > kMaxCandidateDepots) {
        return make_unavailable(
            request, norm_lang, "too_many_depots", std::move(launch_entries), true);
    }

    const std::string_view target_os = target_depot_os_token(request.platform);
    const bool free_to_download = is_kv_true(app_kv["common"]["FreeToDownload"]);

    uint64_t total_download = 0;
    uint64_t total_installed = 0;
    std::vector<SelectedDepot> selected;

    for (const auto& [depot_id, depot_ptr] : candidate_depots) {
        const protocol::KeyValue& depot = *depot_ptr;
        const protocol::KeyValue& config = depot["config"];

        const std::string oslist = config["oslist"].as_string();
        if (!core::trim(oslist).empty() && !oslist_contains(oslist, target_os)) {
            continue;
        }
        const std::string osarch = config["osarch"].as_string();
        if (!core::trim(osarch).empty() && core::trim(osarch) != request.architecture) {
            continue;
        }
        const std::string depot_lang = config["language"].as_string();
        if (!core::trim(depot_lang).empty() &&
            core::ascii_tolower(core::trim(depot_lang)) != norm_lang) {
            continue;
        }
        if (is_kv_true(config["lowviolence"])) {
            continue;
        }

        if (entitled_depots != nullptr) {
            if (!free_to_download && !entitled_depots->contains(depot_id)) {
                continue;
            }
        } else {
            const auto& dlc_node = depot["dlcappid"];
            if (dlc_node.is_valid() && dlc_node.has_value && !dlc_node.value.empty() &&
                dlc_node.value != "0") {
                return make_unavailable(
                    request, norm_lang, "dlc_ownership_unknown", std::move(launch_entries), true);
            }
        }

        const protocol::KeyValue* source = &depot;
        uint32_t source_app = request.app_id;
        std::unordered_set<uint32_t> seen_apps;
        seen_apps.insert(source_app);

        while ((*source)["manifests"].children.empty()) {
            const auto& from_node = (*source)["depotfromapp"];
            if (!from_node.is_valid() || !from_node.has_value) {
                break;
            }
            uint32_t parent_app = 0;
            if (!parse_strict_uint32(from_node.value, parent_app) || parent_app == 0) {
                break;
            }
            if (!seen_apps.insert(parent_app).second || seen_apps.size() > kMaxSharedDepotDepth) {
                return make_unavailable(
                    request, norm_lang, "shared_depot_cycle", std::move(launch_entries), true);
            }
            auto parent_it = apps.find(parent_app);
            if (parent_it == apps.end() || !parent_it->second.kv.is_valid()) {
                return make_unavailable(
                    request, norm_lang, "shared_depot_metadata_missing", std::move(launch_entries), true);
            }
            source_app = parent_app;
            source = &(parent_it->second.kv["depots"][depot.name]);
        }

        const protocol::KeyValue& manifest = (*source)["manifests"][request.branch];
        uint64_t gid = 0;
        uint64_t size_bytes = 0;
        uint64_t download_bytes = 0;
        if (!manifest.is_valid() ||
            !parse_strict_uint64(manifest["gid"].as_string(), gid) ||
            gid == 0 ||
            gid == std::numeric_limits<uint64_t>::max() ||
            !parse_strict_uint64(manifest["size"].as_string(), size_bytes) ||
            !parse_strict_uint64(manifest["download"].as_string(), download_bytes)) {
            return make_unavailable(
                request, norm_lang, "manifest_size_unavailable", std::move(launch_entries), true);
        }

        if (total_download > std::numeric_limits<uint64_t>::max() - download_bytes ||
            total_installed > std::numeric_limits<uint64_t>::max() - size_bytes) {
            return make_unavailable(
                request, norm_lang, "size_overflow", std::move(launch_entries), true);
        }
        total_download += download_bytes;
        total_installed += size_bytes;

        SelectedDepot sd;
        sd.depot_id = depot_id;
        sd.source_app_id = source_app;
        sd.manifest_id = gid;
        sd.download_bytes = download_bytes;
        sd.installed_bytes = size_bytes;
        sd.encrypted = is_kv_true((*source)["encrypted"]) || is_kv_true(depot["encrypted"]);
        selected.push_back(sd);
    }

    if (selected.empty()) {
        return make_unavailable(
            request, norm_lang, "no_selected_depots", std::move(launch_entries), true);
    }

    std::sort(selected.begin(), selected.end(), [](const SelectedDepot& a, const SelectedDepot& b) {
        return a.depot_id < b.depot_id;
    });

    InstallPlanModel plan;
    plan.app_id = request.app_id;
    plan.platform = request.platform;
    plan.platform_name = platform_to_string(request.platform);
    plan.branch = request.branch;
    plan.language = norm_lang;
    plan.architecture = request.architecture;
    plan.download_bytes = total_download;
    plan.installed_bytes = total_installed;
    plan.required_bytes = 0;
    plan.has_download_bytes = true;
    plan.has_installed_bytes = true;
    plan.has_required_bytes = false;
    plan.verified = false;
    plan.available = true;
    plan.launch_metadata_available = true;
    plan.source = "steam_pics";
    plan.basis = "selected_depot_payload_totals";
    plan.status = "available";
    plan.reason = (entitled_depots == nullptr)
        ? "account_selection_unverified"
        : "depot_access_check_required";
    plan.depots = std::move(selected);
    plan.launch_entries = std::move(launch_entries);
    plan.assumptions = default_assumptions();
    plan.fingerprint_sha256 = compute_fingerprint(
        plan.app_id,
        plan.platform_name,
        plan.branch,
        plan.language,
        plan.architecture,
        plan.depots);

    return plan;
}

} // namespace readysteam::content
