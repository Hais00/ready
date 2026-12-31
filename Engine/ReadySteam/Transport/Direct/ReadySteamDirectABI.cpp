// SPDX-License-Identifier: GPL-3.0-only
#include <ReadySteam/ReadySteam.h>

#include "Core/Crypto.hpp"
#include "Core/StringUtils.hpp"
#include "Session/ProfileSession.hpp"
#include "Session/SessionManager.hpp"
#include "Session/SessionPort.hpp"
#include "IPC/IpcSessionBridge.hpp"

#include <openssl/crypto.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

struct rs_runtime_s {
    std::shared_ptr<readysteam::session::SessionManager> manager;
};

struct rs_session_s {
    std::shared_ptr<readysteam::session::SessionManager> manager;
    std::shared_ptr<readysteam::session::SessionPort> session;
};

namespace {

template <typename T>
rs_error_t validate_header(const T* obj, size_t minimum_size = sizeof(T)) noexcept {
    if (!obj) {
        return RS_ERR_INVALID_ARG;
    }
    if (obj->header.struct_size < minimum_size) {
        return RS_ERR_ABI_MISMATCH;
    }
    if (RS_ABI_VERSION_MAJOR_OF(obj->header.abi_version) != RS_ABI_VERSION_MAJOR) {
        return RS_ERR_ABI_MISMATCH;
    }
    return RS_OK;
}

bool valid_nonempty_cstr(const char* s, size_t max_len = 65536) noexcept {
    if (!s || s[0] == '\0') {
        return false;
    }
    return strnlen(s, max_len + 1) <= max_len;
}

bool valid_optional_cstr(const char* s, size_t max_len = 65536) noexcept {
    if (!s) {
        return true;
    }
    return strnlen(s, max_len + 1) <= max_len;
}

std::shared_ptr<readysteam::session::SessionPort> get_live_session(rs_session_t session) {
    if (!session || !session->session || session->session->is_destroyed()) {
        return nullptr;
    }
    return session->session;
}

} // namespace

RS_EXTERN_C_BEGIN

RS_API uint32_t rs_abi_version(void) {
    return RS_ABI_VERSION;
}

RS_API const char * rs_version_string(void) {
    return RS_VERSION_STRING;
}

RS_API const char * rs_error_string(rs_error_t error) {
    switch (error) {
        case RS_OK: return "ok";
        case RS_ERR_INVALID_ARG: return "invalid_arg";
        case RS_ERR_ABI_MISMATCH: return "abi_mismatch";
        case RS_ERR_NOT_INITIALIZED: return "not_initialized";
        case RS_ERR_BUSY: return "busy";
        case RS_ERR_CANCELLED: return "cancelled";
        case RS_ERR_TIMEOUT: return "timeout";
        case RS_ERR_NETWORK: return "network";
        case RS_ERR_DISCONNECTED: return "disconnected";
        case RS_ERR_NOT_ONLINE: return "not_online";
        case RS_ERR_RATE_LIMITED: return "rate_limited";
        case RS_ERR_AUTH_REQUIRED: return "auth_required";
        case RS_ERR_AUTH_FAILED: return "auth_failed";
        case RS_ERR_INVALID_GUARD_CODE: return "invalid_guard_code";
        case RS_ERR_CREDENTIALS_REJECTED: return "credentials_rejected";
        case RS_ERR_REMOTE_KICK: return "remote_kick";
        case RS_ERR_NOT_AUTHORIZED: return "not_authorized";
        case RS_ERR_ACCOUNT_MISMATCH: return "account_mismatch";
        case RS_ERR_PROFILE_ISOLATION: return "profile_isolation";
        case RS_ERR_PROTOCOL: return "protocol";
        case RS_ERR_CLOUD_CONFLICT: return "cloud_conflict";
        case RS_ERR_CLOUD_VERSION_CHANGED: return "cloud_version_changed";
        case RS_ERR_CLOUD_INTEGRITY: return "cloud_integrity";
        case RS_ERR_CLOUD_TOO_LARGE: return "cloud_too_large";
        case RS_ERR_IO: return "io";
        case RS_ERR_INTERNAL: return "internal";
        case RS_ERR_NOT_IMPLEMENTED: return "not_implemented";
        case RS_ERR_NOT_FOUND: return "not_found";
        case RS_ERR_ALREADY_EXISTS: return "already_exists";
        case RS_ERR_NOT_A_FRIEND: return "not_a_friend";
        case RS_ERR_REQUEST_NO_LONGER_PENDING: return "request_no_longer_pending";
        case RS_ERR_INVITE_EXPIRED: return "invite_expired";
        case RS_ERR_GAME_JOIN_NOT_PUBLISHED: return "game_join_not_published";
        case RS_ERR_ACHIEVEMENT_SCHEMA_CHANGED: return "achievement_schema_changed";
        case RS_ERR_CHAT_SEND_REJECTED: return "chat_send_rejected";
        default: return "unknown_error";
    }
}

RS_API rs_error_t rs_runtime_create(
    const rs_runtime_config_t * config,
    rs_runtime_t * out_runtime) {
    try {
        if (!out_runtime) {
            return RS_ERR_INVALID_ARG;
        }
        *out_runtime = nullptr;

        const rs_error_t hdr_err = validate_header(config);
        if (hdr_err != RS_OK) {
            return hdr_err;
        }
        if (!valid_optional_cstr(config->data_root_path, 4096) ||
            !valid_optional_cstr(config->device_friendly_name, 128)) {
            return RS_ERR_INVALID_ARG;
        }
        if (config->transport_mode != RS_TRANSPORT_DIRECT &&
            config->transport_mode != RS_TRANSPORT_IPC) {
            return RS_ERR_INVALID_ARG;
        }
        if (config->log_level > RS_LOG_DEBUG) {
            return RS_ERR_INVALID_ARG;
        }

        readysteam::session::RuntimeConfig rt_cfg;
        if (config->data_root_path) {
            rt_cfg.data_root_path = config->data_root_path;
        }
        if (config->device_friendly_name && config->device_friendly_name[0] != '\0') {
            rt_cfg.device_friendly_name = config->device_friendly_name;
        }
        rt_cfg.transport_mode = config->transport_mode;
        rt_cfg.flags = config->flags;

        auto mgr = std::make_shared<readysteam::session::SessionManager>(
            std::move(rt_cfg),
            config->log_level,
            config->log_callback,
            config->log_user_data);

        auto* rt = new rs_runtime_s{std::move(mgr)};
        *out_runtime = rt;
        return RS_OK;
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API void rs_runtime_destroy(rs_runtime_t runtime) {
    try {
        if (!runtime) {
            return;
        }
        if (runtime->manager) {
            runtime->manager->shutdown();
        }
        delete runtime;
    } catch (...) {
    }
}

RS_API rs_error_t rs_session_create(
    rs_runtime_t runtime,
    const rs_session_config_t * config,
    rs_event_callback_t on_event,
    void * user_data,
    rs_session_t * out_session) {
    try {
        if (!out_session) {
            return RS_ERR_INVALID_ARG;
        }
        *out_session = nullptr;
        if (!runtime || !runtime->manager) {
            return RS_ERR_NOT_INITIALIZED;
        }
        const rs_error_t hdr_err = validate_header(config);
        if (hdr_err != RS_OK) {
            return hdr_err;
        }
        if (!valid_optional_cstr(config->cache_dir_path, 4096) ||
            !valid_optional_cstr(config->ipc_socket_path, 4096)) {
            return RS_ERR_INVALID_ARG;
        }

        readysteam::session::ProfileSessionConfig sc;
        std::memcpy(sc.profile_uuid.data(), config->profile_uuid, 16);
        std::memcpy(sc.generation_uuid.data(), config->generation_uuid, 16);
        sc.login_id = config->login_id;
        sc.heartbeat_interval_sec = config->heartbeat_interval_sec;
        sc.request_timeout_sec = config->request_timeout_sec;
        sc.flags = config->flags;
        sc.device_friendly_name = runtime->manager->config().device_friendly_name;
        if (config->cache_dir_path) {
            sc.cache_dir_path = config->cache_dir_path;
        }
        if (config->ipc_socket_path) {
            sc.ipc_socket_path = config->ipc_socket_path;
        }

        if (runtime->manager->config().transport_mode == RS_TRANSPORT_IPC) {
            if (sc.ipc_socket_path.empty()) {
                return RS_ERR_INVALID_ARG;
            }
            return RS_ERR_AUTH_REQUIRED;
        }

        std::shared_ptr<readysteam::session::ProfileSession> impl;
        const rs_error_t err = runtime->manager->create_session(
            std::move(sc), on_event, user_data, impl);
        if (err != RS_OK) {
            return err;
        }

        *out_session = new rs_session_s{runtime->manager, std::move(impl)};
        return RS_OK;
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_session_create_ipc(
    rs_runtime_t runtime,
    const rs_session_config_t * config,
    const uint8_t * ipc_secret,
    uint32_t ipc_secret_len,
    rs_event_callback_t on_event,
    void * user_data,
    rs_session_t * out_session) {
    try {
        if (!out_session) {
            return RS_ERR_INVALID_ARG;
        }
        *out_session = nullptr;
        if (!runtime || !runtime->manager) {
            return RS_ERR_NOT_INITIALIZED;
        }
        const rs_error_t hdr_err = validate_header(config);
        if (hdr_err != RS_OK) {
            return hdr_err;
        }
        if (!ipc_secret || ipc_secret_len != readysteam::transport::ipc::kIpcSecretBytes ||
            !valid_nonempty_cstr(config->ipc_socket_path, 4096) ||
            !valid_optional_cstr(config->cache_dir_path, 4096)) {
            return RS_ERR_INVALID_ARG;
        }
        if (runtime->manager->config().transport_mode != RS_TRANSPORT_IPC) {
            return RS_ERR_INVALID_ARG;
        }

        readysteam::session::ProfileSessionConfig sc;
        std::memcpy(sc.profile_uuid.data(), config->profile_uuid, 16);
        std::memcpy(sc.generation_uuid.data(), config->generation_uuid, 16);
        sc.login_id = config->login_id;
        sc.heartbeat_interval_sec = config->heartbeat_interval_sec;
        sc.request_timeout_sec = config->request_timeout_sec;
        sc.flags = config->flags;
        sc.device_friendly_name = runtime->manager->config().device_friendly_name;
        if (config->cache_dir_path) {
            sc.cache_dir_path = config->cache_dir_path;
        }
        sc.ipc_socket_path = config->ipc_socket_path;

        std::array<uint8_t, readysteam::transport::ipc::kIpcSecretBytes> secret{};
        std::memcpy(secret.data(), ipc_secret, secret.size());

        auto client = std::make_shared<readysteam::transport::ipc::IpcSessionClient>(
            std::move(sc),
            secret,
            runtime->manager->logger(),
            on_event,
            user_data);
        OPENSSL_cleanse(secret.data(), secret.size());

        const rs_error_t conn_err = client->connect_and_handshake();
        if (conn_err != RS_OK) {
            client->destroy();
            return conn_err;
        }

        const rs_error_t reg_err = runtime->manager->register_session(client);
        if (reg_err != RS_OK) {
            client->destroy();
            return reg_err;
        }

        *out_session = new rs_session_s{runtime->manager, std::move(client)};
        return RS_OK;
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API void rs_session_destroy(rs_session_t session) {
    try {
        if (!session) {
            return;
        }
        if (session->manager && session->session) {
            session->manager->destroy_session(session->session);
        } else if (session->session) {
            session->session->destroy();
        }
        delete session;
    } catch (...) {
    }
}

RS_API rs_error_t rs_auth_begin_qr(
    rs_session_t session,
    const rs_auth_qr_request_t * req,
    rs_request_id_t * out_req_id,
    rs_auth_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) {
            return RS_ERR_INVALID_ARG;
        }
        *out_req_id = RS_REQUEST_ID_INVALID;
        const rs_error_t hdr_err = validate_header(req);
        if (hdr_err != RS_OK) {
            return hdr_err;
        }
        if (!cb || !valid_optional_cstr(req->device_friendly_name, 128)) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) {
            return RS_ERR_NOT_INITIALIZED;
        }
        std::string friendly = req->device_friendly_name ? req->device_friendly_name : "";
        return impl->begin_qr_auth(friendly, req->persistent_session, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_auth_begin_credentials(
    rs_session_t session,
    const rs_auth_credentials_request_t * req,
    rs_request_id_t * out_req_id,
    rs_auth_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) {
            return RS_ERR_INVALID_ARG;
        }
        *out_req_id = RS_REQUEST_ID_INVALID;
        const rs_error_t hdr_err = validate_header(req);
        if (hdr_err != RS_OK) {
            return hdr_err;
        }
        if (!cb ||
            !valid_nonempty_cstr(req->username, 64) ||
            !valid_nonempty_cstr(req->password, 1024) ||
            !valid_optional_cstr(req->device_friendly_name, 128)) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) {
            return RS_ERR_NOT_INITIALIZED;
        }
        readysteam::core::SecretBuffer password(std::string_view(req->password));
        std::string friendly = req->device_friendly_name ? req->device_friendly_name : "";
        return impl->begin_credentials_auth(
            req->username,
            std::move(password),
            friendly,
            req->persistent_session,
            out_req_id,
            cb,
            ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_auth_select_guard_method(
    rs_session_t session,
    const char* challenge_id,
    rs_guard_method_t method) {
    try {
        if (!valid_nonempty_cstr(challenge_id, 63) ||
            !readysteam::auth::GuardChallengeStateMachine::is_valid_method(method)) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        return impl ? impl->select_guard_method(challenge_id, method) : RS_ERR_NOT_INITIALIZED;
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_auth_submit_guard_code(
    rs_session_t session,
    const rs_auth_guard_request_t * req,
    rs_request_id_t * out_req_id,
    rs_status_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) {
            return RS_ERR_INVALID_ARG;
        }
        *out_req_id = RS_REQUEST_ID_INVALID;
        const rs_error_t hdr_err = validate_header(req);
        if (hdr_err != RS_OK) {
            return hdr_err;
        }
        if (!cb ||
            !valid_nonempty_cstr(req->challenge_id, 63) ||
            !valid_nonempty_cstr(req->code, 16)) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) {
            return RS_ERR_NOT_INITIALIZED;
        }
        return impl->submit_guard_code(req->challenge_id, req->code, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_session_connect(
    rs_session_t session,
    const rs_connect_request_t * req,
    rs_request_id_t * out_req_id,
    rs_connect_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) {
            return RS_ERR_INVALID_ARG;
        }
        *out_req_id = RS_REQUEST_ID_INVALID;
        const rs_error_t hdr_err = validate_header(req);
        if (hdr_err != RS_OK) {
            return hdr_err;
        }
        if (!cb ||
            !valid_nonempty_cstr(req->username, 64) ||
            !valid_nonempty_cstr(req->refresh_token, 8192)) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) {
            return RS_ERR_NOT_INITIALIZED;
        }
        readysteam::core::SecretBuffer token(std::string_view(req->refresh_token));
        return impl->connect_with_token(
            req->username, std::move(token), req->login_id, req->flags, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_session_reconnect(
    rs_session_t session,
    rs_request_id_t * out_req_id,
    rs_connect_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id || !cb) {
            return RS_ERR_INVALID_ARG;
        }
        *out_req_id = RS_REQUEST_ID_INVALID;
        auto impl = get_live_session(session);
        if (!impl) {
            return RS_ERR_NOT_INITIALIZED;
        }
        return impl->reconnect(out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_session_go_offline(
    rs_session_t session,
    rs_request_id_t * out_req_id,
    rs_status_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id || !cb) {
            return RS_ERR_INVALID_ARG;
        }
        *out_req_id = RS_REQUEST_ID_INVALID;
        auto impl = get_live_session(session);
        if (!impl) {
            return RS_ERR_NOT_INITIALIZED;
        }
        return impl->go_offline(out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_session_logout(
    rs_session_t session,
    bool forget_credentials,
    rs_request_id_t * out_req_id,
    rs_status_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id || !cb) {
            return RS_ERR_INVALID_ARG;
        }
        *out_req_id = RS_REQUEST_ID_INVALID;
        auto impl = get_live_session(session);
        if (!impl) {
            return RS_ERR_NOT_INITIALIZED;
        }
        return impl->logout(forget_credentials, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_request_cancel(
    rs_session_t session,
    rs_request_id_t req_id) {
    try {
        if (req_id == RS_REQUEST_ID_INVALID) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) {
            return RS_ERR_NOT_INITIALIZED;
        }
        return impl->cancel_request(req_id);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_session_get_snapshot(
    rs_session_t session,
    rs_session_snapshot_t * * out_snapshot) {
    try {
        if (!out_snapshot) {
            return RS_ERR_INVALID_ARG;
        }
        *out_snapshot = nullptr;
        auto impl = get_live_session(session);
        if (!impl) {
            return RS_ERR_NOT_INITIALIZED;
        }
        return impl->get_snapshot(out_snapshot);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_library_fetch(
    rs_session_t session,
    const rs_library_fetch_request_t * req,
    rs_request_id_t * out_req_id,
    rs_library_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) {
            return RS_ERR_INVALID_ARG;
        }
        *out_req_id = RS_REQUEST_ID_INVALID;
        const rs_error_t hdr_err = validate_header(req);
        if (hdr_err != RS_OK) {
            return hdr_err;
        }
        if (!cb || !valid_optional_cstr(req->language, 32)) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) {
            return RS_ERR_NOT_INITIALIZED;
        }
        std::string lang = req->language ? req->language : "english";
        return impl->fetch_library(
            req->paged,
            req->include_free_sub,
            req->include_played_free_games,
            req->page_size,
            std::move(lang),
            out_req_id,
            cb,
            ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_friends_fetch(
    rs_session_t session,
    const rs_friends_fetch_request_t * req,
    rs_request_id_t * out_req_id,
    rs_friends_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) {
            return RS_ERR_INVALID_ARG;
        }
        *out_req_id = RS_REQUEST_ID_INVALID;
        const rs_error_t hdr_err = validate_header(req);
        if (hdr_err != RS_OK) {
            return hdr_err;
        }
        if (!cb || req->limit > RS_MAX_FRIENDS_ITEMS) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) {
            return RS_ERR_NOT_INITIALIZED;
        }
        return impl->fetch_friends(req->offset, req->limit, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_social_set_presence(
    rs_session_t session,
    rs_persona_state_t persona_state,
    rs_request_id_t * out_req_id,
    rs_status_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id || !cb || persona_state > RS_PERSONA_INVISIBLE) {
            return RS_ERR_INVALID_ARG;
        }
        *out_req_id = RS_REQUEST_ID_INVALID;
        auto impl = get_live_session(session);
        if (!impl) {
            return RS_ERR_NOT_INITIALIZED;
        }
        return impl->set_presence(persona_state, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

/* ============================================================================
 * Phase 3-4 Interfaces
 * ========================================================================== */

RS_API rs_error_t rs_catalog_fetch_details(
    rs_session_t session,
    const rs_catalog_details_request_t * req,
    rs_request_id_t * out_req_id,
    rs_catalog_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        const rs_error_t hdr_err = validate_header(req);
        if (hdr_err != RS_OK) return hdr_err;
        if (!cb || req->app_id == RS_APP_ID_INVALID || !valid_optional_cstr(req->language, 32)) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        std::string lang = req->language ? req->language : "english";
        return impl->fetch_catalog_details(
            req->app_id, req->bypass_cache, std::move(lang), out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_licensing_authorize_game(
    rs_session_t session,
    const rs_game_auth_request_t * req,
    rs_request_id_t * out_req_id,
    rs_game_auth_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        const rs_error_t hdr_err = validate_header(req);
        if (hdr_err != RS_OK) return hdr_err;
        if (!cb || req->app_id == RS_APP_ID_INVALID) return RS_ERR_INVALID_ARG;
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        return impl->authorize_game(req->app_id, req->flags, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_content_get_install_size_overview(
    rs_session_t session,
    const rs_install_plan_request_t * req,
    rs_request_id_t * out_req_id,
    rs_install_plan_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        const rs_error_t hdr_err = validate_header(req);
        if (hdr_err != RS_OK) return hdr_err;
        if (!cb || req->app_id == RS_APP_ID_INVALID ||
            !valid_optional_cstr(req->branch, 64) ||
            !valid_optional_cstr(req->language, 32) ||
            !valid_optional_cstr(req->architecture, 16)) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        std::string branch = req->branch ? req->branch : "";
        std::string lang = req->language ? req->language : "";
        std::string arch = req->architecture ? req->architecture : "";
        return impl->get_install_size_overview(
            req->app_id,
            req->platform,
            std::move(branch),
            std::move(lang),
            std::move(arch),
            out_req_id,
            cb,
            ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_content_build_install_plan(
    rs_session_t session,
    const rs_install_plan_request_t * req,
    bool verify_depot_keys,
    rs_request_id_t * out_req_id,
    rs_install_plan_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        const rs_error_t hdr_err = validate_header(req);
        if (hdr_err != RS_OK) return hdr_err;
        if (!cb || req->app_id == RS_APP_ID_INVALID ||
            !valid_optional_cstr(req->branch, 64) ||
            !valid_optional_cstr(req->language, 32) ||
            !valid_optional_cstr(req->architecture, 16)) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        std::string branch = req->branch ? req->branch : "";
        std::string lang = req->language ? req->language : "";
        std::string arch = req->architecture ? req->architecture : "";
        return impl->build_install_plan(
            req->app_id,
            req->platform,
            std::move(branch),
            std::move(lang),
            std::move(arch),
            verify_depot_keys,
            out_req_id,
            cb,
            ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_content_install(
    rs_session_t session,
    const rs_content_install_request_t* req,
    rs_request_id_t* out_req_id,
    rs_content_install_progress_callback_t progress,
    void* progress_ctx,
    rs_content_install_callback_t completion,
    void* completion_ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        const auto header = validate_header(req);
        if (header != RS_OK) return header;
        if (!completion || !req->app_id || !req->steam_id || req->mode > RS_CONTENT_INSPECT_UPDATE ||
            !valid_optional_cstr(req->branch, 64) || !valid_optional_cstr(req->language, 32) ||
            !valid_optional_cstr(req->architecture, 16) || !valid_optional_cstr(req->variant_id, 256) ||
            !valid_optional_cstr(req->target_volume_uuid, 36) ||
            !valid_nonempty_cstr(req->plan_fingerprint_sha256, 64) ||
            !valid_optional_cstr(req->previous_plan_fingerprint_sha256, 64) ||
            !valid_nonempty_cstr(req->target_directory, 4096) ||
            !valid_nonempty_cstr(req->state_root, 4096) || !valid_nonempty_cstr(req->job_uuid, 36)) {
            return RS_ERR_INVALID_ARG;
        }
        const auto live = get_live_session(session);
        if (!live) return RS_ERR_NOT_INITIALIZED;
        auto native = std::dynamic_pointer_cast<readysteam::session::ProfileSession>(live);
        if (!native) return RS_ERR_NOT_IMPLEMENTED;
        readysteam::content::ContentInstallRequest request;
        request.selection.app_id = req->app_id;
        request.selection.platform = req->platform;
        if (req->branch) request.selection.branch = req->branch;
        if (req->language) request.selection.language = req->language;
        if (req->architecture) request.selection.architecture = req->architecture;
        request.expected_fingerprint = req->plan_fingerprint_sha256;
        if (req->previous_plan_fingerprint_sha256) request.previous_fingerprint = req->previous_plan_fingerprint_sha256;
        request.steam_id = req->steam_id;
        request.target = req->target_directory;
        request.state_root = req->state_root;
        request.job_id = req->job_uuid;
        if (req->variant_id) request.variant_id = req->variant_id;
        request.mode = req->mode;
        request.reserved_bytes = req->reserved_bytes;
        request.target_device = req->target_device;
        request.target_inode = req->target_inode;
        if (req->target_volume_uuid) request.target_volume_uuid = req->target_volume_uuid;
        return native->content_install(std::move(request), out_req_id, progress, progress_ctx,
            completion, completion_ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_social_set_persona_name(
    rs_session_t session,
    const char * display_name,
    rs_request_id_t * out_req_id,
    rs_social_mutation_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        if (!cb || !valid_nonempty_cstr(display_name, 128)) return RS_ERR_INVALID_ARG;
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        return impl->set_persona_name(display_name, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_social_friend_action(
    rs_session_t session,
    rs_friend_action_t action,
    rs_steam_id_t target_steam_id,
    rs_request_id_t * out_req_id,
    rs_social_mutation_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        if (!cb ||
            action < RS_FRIEND_ACTION_ADD || action > RS_FRIEND_ACTION_DECLINE_REQUEST ||
            target_steam_id == RS_STEAM_ID_INVALID) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        return impl->friend_action(action, target_steam_id, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_social_get_privacy(
    rs_session_t session,
    rs_request_id_t * out_req_id,
    rs_privacy_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        if (!cb) return RS_ERR_INVALID_ARG;
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        return impl->get_privacy(out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_social_get_presence(
    rs_session_t session,
    rs_request_id_t * out_req_id,
    rs_presence_details_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        if (!cb) return RS_ERR_INVALID_ARG;
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        return impl->get_presence(out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_social_chat_history(
    rs_session_t session,
    rs_steam_id_t peer_steam_id,
    rs_request_id_t * out_req_id,
    rs_chat_history_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        if (!cb || peer_steam_id == RS_STEAM_ID_INVALID) return RS_ERR_INVALID_ARG;
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        return impl->chat_history(peer_steam_id, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_social_chat_send(
    rs_session_t session,
    const rs_chat_send_request_t * req,
    rs_request_id_t * out_req_id,
    rs_chat_send_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        const rs_error_t hdr_err = validate_header(req);
        if (hdr_err != RS_OK) return hdr_err;
        if (!cb || req->peer_steam_id == RS_STEAM_ID_INVALID ||
            !valid_nonempty_cstr(req->message_uuid, 64) ||
            !valid_nonempty_cstr(req->text, RS_MAX_CHAT_TEXT_BYTES)) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        return impl->chat_send(
            req->peer_steam_id, req->message_uuid, req->text, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_social_request_rich_presence(
    rs_session_t session,
    rs_steam_id_t peer_steam_id,
    rs_request_id_t * out_req_id,
    rs_status_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        if (!cb || peer_steam_id == RS_STEAM_ID_INVALID) return RS_ERR_INVALID_ARG;
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        return impl->request_rich_presence(peer_steam_id, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_social_get_game_join_state(
    rs_session_t session,
    rs_app_id_t app_id,
    rs_request_id_t * out_req_id,
    rs_join_state_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        if (!cb || app_id == RS_APP_ID_INVALID) return RS_ERR_INVALID_ARG;
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        return impl->get_game_join_state(app_id, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_social_invite_to_game(
    rs_session_t session,
    rs_steam_id_t peer_steam_id,
    rs_app_id_t app_id,
    rs_request_id_t * out_req_id,
    rs_status_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        if (!cb || peer_steam_id == RS_STEAM_ID_INVALID || app_id == RS_APP_ID_INVALID) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        return impl->invite_to_game(peer_steam_id, app_id, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_social_prepare_join(
    rs_session_t session,
    const char * invite_id,
    rs_request_id_t * out_req_id,
    rs_prepare_join_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        if (!cb || !valid_nonempty_cstr(invite_id, 64)) return RS_ERR_INVALID_ARG;
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        return impl->prepare_join(invite_id, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_social_dismiss_invite(
    rs_session_t session,
    const char * invite_id,
    rs_request_id_t * out_req_id,
    rs_status_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        if (!cb || !valid_nonempty_cstr(invite_id, 64)) return RS_ERR_INVALID_ARG;
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        return impl->dismiss_invite(invite_id, out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_achievements_fetch(
    rs_session_t session,
    const rs_achievements_request_t * req,
    rs_request_id_t * out_req_id,
    rs_achievements_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        const rs_error_t hdr_err = validate_header(req);
        if (hdr_err != RS_OK) return hdr_err;
        if (!cb || req->app_id == RS_APP_ID_INVALID || !valid_optional_cstr(req->language, 32)) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        std::string lang = req->language ? req->language : "";
        return impl->fetch_achievements(
            req->app_id, req->offset, req->limit, req->refresh, std::move(lang),
            out_req_id, cb, ctx);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_cloud_list(
    rs_session_t session,
    const rs_cloud_list_request_t * req,
    rs_request_id_t * out_req_id,
    rs_cloud_list_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        constexpr size_t minimum = offsetof(rs_cloud_list_request_t, offset) + sizeof(req->offset);
        const rs_error_t hdr_err = validate_header(req, minimum);
        if (hdr_err != RS_OK) return hdr_err;
        const auto expected = req->header.struct_size >= sizeof(rs_cloud_list_request_t) ? req->expected_account : 0;
        if (!cb || req->app_id == RS_APP_ID_INVALID) return RS_ERR_INVALID_ARG;
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        return impl->cloud_list(req->app_id, req->offset, out_req_id, cb, ctx, expected);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_cloud_download(
    rs_session_t session,
    const rs_cloud_download_request_t * req,
    rs_request_id_t * out_req_id,
    rs_cloud_transfer_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        constexpr size_t minimum = offsetof(rs_cloud_download_request_t, destination_path) + sizeof(req->destination_path);
        const rs_error_t hdr_err = validate_header(req, minimum);
        if (hdr_err != RS_OK) return hdr_err;
        const auto expected = req->header.struct_size >= sizeof(rs_cloud_download_request_t) ? req->expected_account : 0;
        if (!cb || req->app_id == RS_APP_ID_INVALID ||
            !valid_nonempty_cstr(req->name, 1024) ||
            !valid_nonempty_cstr(req->expected_sha1_hex, 64) ||
            !valid_nonempty_cstr(req->destination_path, 4096)) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        return impl->cloud_download(
            req->app_id,
            req->offset,
            req->name,
            req->expected_sha1_hex,
            req->destination_path,
            out_req_id,
            cb,
            ctx, expected);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

RS_API rs_error_t rs_cloud_upload(
    rs_session_t session,
    const rs_cloud_upload_request_t * req,
    rs_request_id_t * out_req_id,
    rs_cloud_transfer_callback_t cb,
    void * ctx) {
    try {
        if (!out_req_id) return RS_ERR_INVALID_ARG;
        *out_req_id = RS_REQUEST_ID_INVALID;
        constexpr size_t minimum = offsetof(rs_cloud_upload_request_t, backup_path) + sizeof(req->backup_path);
        const rs_error_t hdr_err = validate_header(req, minimum);
        if (hdr_err != RS_OK) return hdr_err;
        const auto expected = req->header.struct_size >= sizeof(rs_cloud_upload_request_t) ? req->expected_account : 0;
        if (!cb || req->app_id == RS_APP_ID_INVALID ||
            !valid_nonempty_cstr(req->name, 1024) ||
            !valid_optional_cstr(req->expected_remote_sha1_hex, 64) ||
            !valid_nonempty_cstr(req->source_path, 4096) ||
            !valid_nonempty_cstr(req->backup_path, 4096)) {
            return RS_ERR_INVALID_ARG;
        }
        auto impl = get_live_session(session);
        if (!impl) return RS_ERR_NOT_INITIALIZED;
        std::string expected_remote = req->expected_remote_sha1_hex ? req->expected_remote_sha1_hex : "";
        return impl->cloud_upload(
            req->app_id,
            req->offset,
            req->name,
            std::move(expected_remote),
            req->source_path,
            req->backup_path,
            out_req_id,
            cb,
            ctx, expected);
    } catch (...) {
        return RS_ERR_INTERNAL;
    }
}

/* ============================================================================
 * Explicit Memory Destructors
 * ========================================================================== */

RS_API void rs_string_free(char * str) {
    std::free(str);
}

RS_API void rs_session_snapshot_free(rs_session_snapshot_t * snapshot) {
    readysteam::session::ProfileSession::free_session_snapshot(snapshot);
}

RS_API void rs_friends_snapshot_free(rs_friends_snapshot_t * snapshot) {
    readysteam::session::ProfileSession::free_friends_snapshot(snapshot);
}

RS_API void rs_library_snapshot_free(rs_library_snapshot_t * snapshot) {
    readysteam::session::ProfileSession::free_library_snapshot(snapshot);
}

RS_API void rs_catalog_details_free(rs_catalog_details_t * details) {
    readysteam::session::ProfileSession::free_catalog_details(details);
}

RS_API void rs_install_plan_free(rs_install_plan_t * plan) {
    readysteam::session::ProfileSession::free_install_plan(plan);
}

RS_API void rs_chat_history_free(rs_chat_history_t * history) {
    readysteam::session::ProfileSession::free_chat_history(history);
}

RS_API void rs_achievements_page_free(rs_achievements_page_t * page) {
    readysteam::session::ProfileSession::free_achievements_page(page);
}

RS_API void rs_cloud_list_result_free(rs_cloud_list_result_t * list_result) {
    readysteam::session::ProfileSession::free_cloud_list_result(list_result);
}

RS_EXTERN_C_END
