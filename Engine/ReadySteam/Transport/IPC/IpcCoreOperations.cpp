// SPDX-License-Identifier: GPL-3.0-only
#include "IPC/IpcCoreOperations.hpp"

#include "Core/ErrorMapping.hpp"
#include "IPC/IpcSessionBridge.hpp"

#include <utility>

namespace readysteam::transport::ipc {

namespace {
constexpr uint32_t max_depots = 4096;
constexpr uint32_t max_launch_entries = 256;
constexpr uint32_t max_catalog_list = 512;

constexpr auto launch_fields = std::array{
    &rs_launch_entry_t::executable, &rs_launch_entry_t::arguments, &rs_launch_entry_t::working_dir,
    &rs_launch_entry_t::launch_type, &rs_launch_entry_t::description, &rs_launch_entry_t::os_list,
    &rs_launch_entry_t::os_arch
};

constexpr auto catalog_fields = std::array{
    &rs_catalog_details_t::title, &rs_catalog_details_t::short_description, &rs_catalog_details_t::description,
    &rs_catalog_details_t::supported_languages, &rs_catalog_details_t::release_date,
    &rs_catalog_details_t::store_url, &rs_catalog_details_t::icon_url, &rs_catalog_details_t::capsule_url,
    &rs_catalog_details_t::hero_url, &rs_catalog_details_t::banner_url, &rs_catalog_details_t::content_type
};

constexpr auto catalog_count_fields = std::array{
    &rs_catalog_details_t::developer_count, &rs_catalog_details_t::publisher_count,
    &rs_catalog_details_t::genre_count, &rs_catalog_details_t::category_count
};

constexpr auto catalog_list_fields = std::array{
    &rs_catalog_details_t::developers, &rs_catalog_details_t::publishers,
    &rs_catalog_details_t::genres, &rs_catalog_details_t::categories
};

struct WireCatalog {
    rs_catalog_details_t result{};
    std::array<std::string, catalog_fields.size()> fields;
    std::array<std::vector<std::string>, catalog_list_fields.size()> lists;
    std::array<std::vector<const char*>, catalog_list_fields.size()> pointers;
};

bool encode_catalog(BinaryWriter& w, const rs_catalog_details_t& result) {
    w.write_u32(result.app_id);
    w.write_u32(result.library_kind);
    w.write_u32(result.platforms_mask);
    w.write_u32(result.achievements_count);
    w.write_u64(result.windows_min_storage_bytes);
    w.write_u64(result.macos_min_storage_bytes);
    w.write_bool(result.metadata_complete);
    w.write_bool(result.content_info_unavailable);
    w.write_bool(result.description_unavailable);
    w.write_bool(result.client_cache_bypassed);
    for (const auto field : catalog_fields) w.write_cstr(result.*field);
    for (std::size_t index = 0; index < catalog_list_fields.size(); ++index) {
        const auto count = result.*catalog_count_fields[index];
        const auto list = result.*catalog_list_fields[index];
        if (count > max_catalog_list || (count != 0 && !list)) return false;
        w.write_u32(count);
        for (uint32_t item = 0; item < count; ++item) w.write_cstr(list[item]);
    }
    return true;
}

bool decode_catalog(BinaryReader& r, WireCatalog& wire) {
    auto& result = wire.result;
    result.header = RS_STRUCT_HEADER_INIT(rs_catalog_details_t);
    if (!r.read_u32(result.app_id) || !r.read_u32(result.library_kind) ||
        !r.read_u32(result.platforms_mask) || !r.read_u32(result.achievements_count) ||
        !r.read_u64(result.windows_min_storage_bytes) || !r.read_u64(result.macos_min_storage_bytes) ||
        !r.read_bool(result.metadata_complete) || !r.read_bool(result.content_info_unavailable) ||
        !r.read_bool(result.description_unavailable) || !r.read_bool(result.client_cache_bypassed)) return false;
    for (std::size_t index = 0; index < catalog_fields.size(); ++index) {
        auto& value = wire.fields[index];
        if (!r.read_str(value) || value.find('\0') != value.npos) return false;
        result.*catalog_fields[index] = value.empty() ? nullptr : value.c_str();
    }
    for (std::size_t index = 0; index < catalog_list_fields.size(); ++index) {
        auto& count = result.*catalog_count_fields[index];
        if (!r.read_u32(count) || count > max_catalog_list) return false;
        auto& values = wire.lists[index];
        auto& pointers = wire.pointers[index];
        values.resize(count);
        pointers.reserve(count);
        for (auto& value : values) {
            if (!r.read_str(value) || value.find('\0') != value.npos) return false;
            pointers.push_back(value.c_str());
        }
        result.*catalog_list_fields[index] = pointers.empty() ? nullptr : pointers.data();
    }
    return true;
}

bool encode_authorization(BinaryWriter& w, const rs_game_auth_result_t& result) {
    w.write_u32(result.app_id);
    w.write_u32(result.steam_eresult);
    w.write_u64(result.steam_id);
    w.write_bool(result.authorized);
    w.write_bool(result.ownership_ticket_received);
    w.write_bool(result.app_matched);
    w.write_bool(result.steam_id_present);
    w.write_bool(result.backend_session_ready);
    w.write_cstr(result.ticket_sha256);
    w.write_cstr(result.stage);
    return true;
}

bool decode_authorization(BinaryReader& r, rs_game_auth_result_t& result) {
    result.header = RS_STRUCT_HEADER_INIT(rs_game_auth_result_t);
    return r.read_u32(result.app_id) && r.read_u32(result.steam_eresult) &&
        r.read_u64(result.steam_id) && r.read_bool(result.authorized) &&
        r.read_bool(result.ownership_ticket_received) && r.read_bool(result.app_matched) &&
        r.read_bool(result.steam_id_present) && r.read_bool(result.backend_session_ready) &&
        r.read_fixed_cstr(result.ticket_sha256) && r.read_fixed_cstr(result.stage);
}

struct Pending {
    std::shared_ptr<IpcRequestContext> request;
    std::weak_ptr<session::ProfileSession> session;
};

template<typename Result, bool (*Encode)(BinaryWriter&, const Result&)>
void finish(rs_request_id_t, const rs_result_info_t* info, const Result* result, void* context) {
    std::unique_ptr<Pending> pending(static_cast<Pending*>(context));
    auto& request = pending->request;
    if (request->is_cancelled()) {
        request->reply_error(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        return;
    }
    auto session = pending->session.lock();
    if (!session || session->current_epoch() != request->session_epoch()) {
        request->reply_error(RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "stale_session_epoch");
        return;
    }
    if (!info || info->error != RS_OK) {
        if (info) request->reply_error(info->error, info->steam_eresult, info->reason_enum,
                                       info->retry_after_sec, info->detail_code);
        else request->reply_error(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "missing_ipc_result");
        return;
    }
    try {
        BinaryWriter output;
        if (result && Encode(output, *result) && output.data().size() <= kIpcMaxPayloadBytes) {
            request->reply(output.data());
            return;
        }
    } catch (...) {
        request->reply_error(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "ipc_encode_failed");
        return;
    }
    request->reply_error(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "invalid_ipc_result");
}

template<class Start, class Callback>
void start_operation(const std::shared_ptr<session::ProfileSession>& session,
                     const std::shared_ptr<IpcRequestContext>& request,
                     Start start, Callback callback) {
    auto* pending = new Pending{request, session};
    rs_request_id_t operation = RS_REQUEST_ID_INVALID;
    const auto error = start(&operation, callback, pending);
    if (error != RS_OK) {
        delete pending;
        request->reply_error(error, 0, RS_FAIL_REASON_NONE, 0, "ipc_operation_rejected");
        return;
    }
    request->set_cancel_handler([session = std::weak_ptr(session), operation] {
        if (auto active = session.lock()) (void)active->cancel_request(operation);
    });
}

bool valid_argument(const std::string& value, size_t max) {
    return value.size() <= max && value.find('\0') == value.npos;
}

struct PlanRequest {
    uint32_t app_id{};
    uint32_t platform{};
    bool verify{};
    std::string branch, language, architecture;
};

bool decode_plan_request(BinaryReader& r, bool build, PlanRequest& request) {
    return r.read_u32(request.app_id) && request.app_id != RS_APP_ID_INVALID &&
        r.read_u32(request.platform) && r.read_str(request.branch) && valid_argument(request.branch, 64) &&
        r.read_str(request.language) && valid_argument(request.language, 32) &&
        r.read_str(request.architecture) && valid_argument(request.architecture, 16) &&
        (!build || r.read_bool(request.verify)) && r.at_end();
}

rs_result_info_t invalid_payload() {
    return core::make_result_info(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "bad_ipc_payload");
}
} // namespace

bool encode_install_plan(BinaryWriter& w, const rs_install_plan_t& result) {
    if (result.depot_count > max_depots || (result.depot_count && !result.depots) ||
        result.launch_count > max_launch_entries || (result.launch_count && !result.launch_entries)) return false;
    w.write_u32(result.app_id);
    w.write_u32(result.platform);
    w.write_cstr(result.branch);
    w.write_cstr(result.language);
    w.write_cstr(result.architecture);
    w.write_u64(result.download_bytes);
    w.write_u64(result.installed_bytes);
    w.write_u64(result.required_bytes);
    w.write_bool(result.has_download_bytes);
    w.write_bool(result.has_installed_bytes);
    w.write_bool(result.has_required_bytes);
    w.write_bool(result.verified);
    w.write_bool(result.available);
    w.write_bool(result.launch_metadata_available);
    w.write_cstr(result.status);
    w.write_cstr(result.reason);
    w.write_cstr(result.fingerprint_sha256);
    w.write_u32(result.depot_count);
    for (uint32_t index = 0; index < result.depot_count; ++index) {
        const auto& depot = result.depots[index];
        w.write_u32(depot.depot_id);
        w.write_u32(depot.source_app_id);
        w.write_u64(depot.manifest_id);
        w.write_u64(depot.download_bytes);
        w.write_u64(depot.installed_bytes);
    }
    w.write_u32(result.launch_count);
    for (uint32_t index = 0; index < result.launch_count; ++index) {
        for (const auto field : launch_fields) w.write_cstr(result.launch_entries[index].*field);
    }
    return true;
}

bool decode_install_plan(BinaryReader& r, WireInstallPlan& wire) {
    auto& result = wire.result;
    result.header = RS_STRUCT_HEADER_INIT(rs_install_plan_t);
    if (!r.read_u32(result.app_id) || !r.read_u32(result.platform) ||
        !r.read_fixed_cstr(result.branch) || !r.read_fixed_cstr(result.language) ||
        !r.read_fixed_cstr(result.architecture) || !r.read_u64(result.download_bytes) ||
        !r.read_u64(result.installed_bytes) || !r.read_u64(result.required_bytes) ||
        !r.read_bool(result.has_download_bytes) || !r.read_bool(result.has_installed_bytes) ||
        !r.read_bool(result.has_required_bytes) || !r.read_bool(result.verified) ||
        !r.read_bool(result.available) || !r.read_bool(result.launch_metadata_available) ||
        !r.read_fixed_cstr(result.status) || !r.read_fixed_cstr(result.reason) ||
        !r.read_fixed_cstr(result.fingerprint_sha256) ||
        !r.read_u32(result.depot_count) || result.depot_count > max_depots) return false;
    wire.depots.resize(result.depot_count);
    for (auto& depot : wire.depots) {
        if (!r.read_u32(depot.depot_id) || !r.read_u32(depot.source_app_id) ||
            !r.read_u64(depot.manifest_id) || !r.read_u64(depot.download_bytes) ||
            !r.read_u64(depot.installed_bytes)) return false;
    }
    if (!r.read_u32(result.launch_count) || result.launch_count > max_launch_entries) return false;
    wire.launch.resize(result.launch_count);
    wire.launch_strings.resize(result.launch_count);
    for (uint32_t index = 0; index < result.launch_count; ++index) {
        auto& entry = wire.launch[index];
        auto& strings = wire.launch_strings[index];
        for (std::size_t field = 0; field < launch_fields.size(); ++field) {
            auto& text = strings[field];
            if (!r.read_str(text) || text.find('\0') != text.npos) return false;
            entry.*launch_fields[field] = text.empty() ? nullptr : text.c_str();
        }
    }
    result.depots = wire.depots.empty() ? nullptr : wire.depots.data();
    result.launch_entries = wire.launch.empty() ? nullptr : wire.launch.data();
    return true;
}

bool dispatch_core_operation(const std::shared_ptr<session::ProfileSession>& session,
                             const std::shared_ptr<IpcRequestContext>& request,
                             std::span<const uint8_t> body) {
    const auto type = static_cast<IpcMsgType>(request->msg_type());
    if (type != IpcMsgType::CatalogFetchDetails && type != IpcMsgType::LicensingAuthorizeGame &&
        type != IpcMsgType::ContentInstallOverview && type != IpcMsgType::ContentBuildInstallPlan) return false;
    if (request->session_epoch() != session->current_epoch()) {
        request->reply_error(RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "stale_session_epoch");
        return true;
    }
    BinaryReader reader(body);
    if (type == IpcMsgType::CatalogFetchDetails) {
        uint32_t app = 0;
        bool bypass = false;
        std::string language;
        if (reader.read_u32(app) && app != RS_APP_ID_INVALID && reader.read_bool(bypass) &&
            reader.read_str(language) && valid_argument(language, 32) && reader.at_end()) {
            start_operation(session, request, [&](auto* out, auto callback, void* context) {
                return session->fetch_catalog_details(app, bypass, std::move(language), out, callback, context);
            }, finish<rs_catalog_details_t, encode_catalog>);
            return true;
        }
    } else if (type == IpcMsgType::LicensingAuthorizeGame) {
        uint32_t app = 0, flags = 0;
        if (reader.read_u32(app) && app != RS_APP_ID_INVALID && reader.read_u32(flags) && reader.at_end()) {
            start_operation(session, request, [&](auto* out, auto callback, void* context) {
                return session->authorize_game(app, flags, out, callback, context);
            }, finish<rs_game_auth_result_t, encode_authorization>);
            return true;
        }
    } else {
        const bool build = type == IpcMsgType::ContentBuildInstallPlan;
        PlanRequest plan;
        if (decode_plan_request(reader, build, plan)) {
            start_operation(session, request, [&](auto* out, auto callback, void* context) {
                if (build) {
                    return session->build_install_plan(plan.app_id, plan.platform, std::move(plan.branch),
                        std::move(plan.language), std::move(plan.architecture), plan.verify, out, callback, context);
                }
                return session->get_install_size_overview(plan.app_id, plan.platform, std::move(plan.branch),
                    std::move(plan.language), std::move(plan.architecture), out, callback, context);
            }, finish<rs_install_plan_t, encode_install_plan>);
            return true;
        }
    }
    request->reply_error(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_ipc_request");
    return true;
}

rs_error_t IpcSessionClient::fetch_catalog_details(
    rs_app_id_t app, bool bypass, std::string language, rs_request_id_t* out,
    rs_catalog_callback_t callback, void* context) {
    if (!callback || !valid_argument(language, 32)) return RS_ERR_INVALID_ARG;
    BinaryWriter w;
    w.write_u32(app);
    w.write_bool(bypass);
    w.write_str(language);
    return submit_extension(IpcMsgType::CatalogFetchDetails, w.data(), out,
        [app, callback, context](auto id, const auto& info, auto bytes) {
            WireCatalog catalog;
            BinaryReader reader(bytes);
            if (info.error != RS_OK) {
                callback(id, &info, nullptr, context);
            } else if (decode_catalog(reader, catalog) && reader.at_end() && catalog.result.app_id == app) {
                callback(id, &info, &catalog.result, context);
            } else {
                const auto bad = invalid_payload();
                callback(id, &bad, nullptr, context);
            }
        });
}

rs_error_t IpcSessionClient::authorize_game(
    rs_app_id_t app, uint32_t flags, rs_request_id_t* out, rs_game_auth_callback_t callback, void* context) {
    if (!callback) return RS_ERR_INVALID_ARG;
    BinaryWriter w;
    w.write_u32(app);
    w.write_u32(flags);
    return submit_extension(IpcMsgType::LicensingAuthorizeGame, w.data(), out,
        [app, callback, context](auto id, const auto& info, auto bytes) {
            rs_game_auth_result_t result{};
            BinaryReader reader(bytes);
            if (info.error != RS_OK) {
                callback(id, &info, nullptr, context);
            } else if (decode_authorization(reader, result) && reader.at_end() && result.app_id == app) {
                callback(id, &info, &result, context);
            } else {
                const auto bad = invalid_payload();
                callback(id, &bad, nullptr, context);
            }
        });
}

rs_error_t IpcSessionClient::request_install_plan(IpcMsgType type, rs_app_id_t app, rs_platform_t platform,
    std::string branch, std::string language, std::string architecture, bool verify, rs_request_id_t* out,
    rs_install_plan_callback_t callback, void* context) {
    if (!callback || !valid_argument(branch, 64) || !valid_argument(language, 32) ||
        !valid_argument(architecture, 16)) return RS_ERR_INVALID_ARG;
    BinaryWriter w;
    w.write_u32(app);
    w.write_u32(platform);
    w.write_str(branch);
    w.write_str(language);
    w.write_str(architecture);
    if (type == IpcMsgType::ContentBuildInstallPlan) w.write_bool(verify);
    return submit_extension(type, w.data(), out,
        [app, platform, callback, context](auto id, const auto& info, auto bytes) {
            WireInstallPlan plan;
            BinaryReader reader(bytes);
            if (info.error != RS_OK) {
                callback(id, &info, nullptr, context);
            } else if (decode_install_plan(reader, plan) && reader.at_end() &&
                       plan.result.app_id == app && plan.result.platform == platform) {
                callback(id, &info, &plan.result, context);
            } else {
                const auto bad = invalid_payload();
                callback(id, &bad, nullptr, context);
            }
        });
}

rs_error_t IpcSessionClient::get_install_size_overview(
    rs_app_id_t app, rs_platform_t platform, std::string branch, std::string language,
    std::string architecture, rs_request_id_t* out, rs_install_plan_callback_t callback, void* context) {
    return request_install_plan(IpcMsgType::ContentInstallOverview, app, platform,
        std::move(branch), std::move(language), std::move(architecture), false, out, callback, context);
}

rs_error_t IpcSessionClient::build_install_plan(
    rs_app_id_t app, rs_platform_t platform, std::string branch, std::string language,
    std::string architecture, bool verify, rs_request_id_t* out, rs_install_plan_callback_t callback, void* context) {
    return request_install_plan(IpcMsgType::ContentBuildInstallPlan, app, platform,
        std::move(branch), std::move(language), std::move(architecture), verify, out, callback, context);
}
} // namespace readysteam::transport::ipc
