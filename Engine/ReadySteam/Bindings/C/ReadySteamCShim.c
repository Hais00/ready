// SPDX-License-Identifier: GPL-3.0-only
#include <ReadySteam/ReadySteam.h>

#ifndef __cplusplus
#  include <string.h>
#else
#  include <cstring>
#endif

/* ============================================================================
 * Compile-Time C ABI Layout & Fixed-Width Invariant Checks
 * ========================================================================== */

RS_STATIC_ASSERT(RS_ABI_VERSION == RS_ABI_VERSION_PACK(1u, 0u, 0u), "ABI version mismatch");
RS_STATIC_ASSERT(RS_ABI_VERSION_MAJOR_OF(RS_ABI_VERSION) == 1u, "ABI major mismatch");
RS_STATIC_ASSERT(RS_ABI_VERSION_MINOR_OF(RS_ABI_VERSION) == 0u, "ABI minor mismatch");
RS_STATIC_ASSERT(RS_ABI_VERSION_PATCH_OF(RS_ABI_VERSION) == 0u, "ABI patch mismatch");

RS_STATIC_ASSERT(sizeof(rs_request_id_t) == 8, "rs_request_id_t size");
RS_STATIC_ASSERT(sizeof(rs_steam_id_t) == 8, "rs_steam_id_t size");
RS_STATIC_ASSERT(sizeof(rs_app_id_t) == 4, "rs_app_id_t size");

/* Verify versioned structs place rs_struct_header_t at offset 0 */
RS_STATIC_ASSERT(offsetof(rs_runtime_config_t, header) == 0, "runtime_config header offset");
RS_STATIC_ASSERT(offsetof(rs_session_config_t, header) == 0, "session_config header offset");
RS_STATIC_ASSERT(offsetof(rs_auth_qr_request_t, header) == 0, "auth_qr_request header offset");
RS_STATIC_ASSERT(offsetof(rs_auth_credentials_request_t, header) == 0, "auth_credentials_request header offset");
RS_STATIC_ASSERT(offsetof(rs_auth_guard_request_t, header) == 0, "auth_guard_request header offset");
RS_STATIC_ASSERT(offsetof(rs_connect_request_t, header) == 0, "connect_request header offset");
RS_STATIC_ASSERT(offsetof(rs_session_snapshot_t, header) == 0, "session_snapshot header offset");
RS_STATIC_ASSERT(offsetof(rs_friends_fetch_request_t, header) == 0, "friends_fetch_request header offset");
RS_STATIC_ASSERT(offsetof(rs_friends_snapshot_t, header) == 0, "friends_snapshot header offset");
RS_STATIC_ASSERT(offsetof(rs_install_plan_request_t, header) == 0, "install_plan_request header offset");
RS_STATIC_ASSERT(offsetof(rs_install_plan_t, header) == 0, "install_plan header offset");
RS_STATIC_ASSERT(offsetof(rs_library_fetch_request_t, header) == 0, "library_fetch_request header offset");
RS_STATIC_ASSERT(offsetof(rs_library_snapshot_t, header) == 0, "library_snapshot header offset");
RS_STATIC_ASSERT(offsetof(rs_catalog_details_request_t, header) == 0, "catalog_details_request header offset");
RS_STATIC_ASSERT(offsetof(rs_catalog_details_t, header) == 0, "catalog_details header offset");
RS_STATIC_ASSERT(offsetof(rs_game_auth_request_t, header) == 0, "game_auth_request header offset");
RS_STATIC_ASSERT(offsetof(rs_game_auth_result_t, header) == 0, "game_auth_result header offset");
RS_STATIC_ASSERT(offsetof(rs_privacy_settings_t, header) == 0, "privacy_settings header offset");
RS_STATIC_ASSERT(offsetof(rs_presence_details_t, header) == 0, "presence_details header offset");
RS_STATIC_ASSERT(offsetof(rs_social_mutation_result_t, header) == 0, "social_mutation_result header offset");
RS_STATIC_ASSERT(offsetof(rs_chat_history_t, header) == 0, "chat_history header offset");
RS_STATIC_ASSERT(offsetof(rs_chat_send_request_t, header) == 0, "chat_send_request header offset");
RS_STATIC_ASSERT(offsetof(rs_chat_send_result_t, header) == 0, "chat_send_result header offset");
RS_STATIC_ASSERT(offsetof(rs_game_join_state_t, header) == 0, "game_join_state header offset");
RS_STATIC_ASSERT(offsetof(rs_prepare_join_result_t, header) == 0, "prepare_join_result header offset");
RS_STATIC_ASSERT(offsetof(rs_achievements_request_t, header) == 0, "achievements_request header offset");
RS_STATIC_ASSERT(offsetof(rs_achievements_page_t, header) == 0, "achievements_page header offset");
RS_STATIC_ASSERT(offsetof(rs_cloud_list_request_t, header) == 0, "cloud_list_request header offset");
RS_STATIC_ASSERT(offsetof(rs_cloud_list_result_t, header) == 0, "cloud_list_result header offset");
RS_STATIC_ASSERT(offsetof(rs_cloud_download_request_t, header) == 0, "cloud_download_request header offset");
RS_STATIC_ASSERT(offsetof(rs_cloud_upload_request_t, header) == 0, "cloud_upload_request header offset");
RS_STATIC_ASSERT(offsetof(rs_cloud_transfer_result_t, header) == 0, "cloud_transfer_result header offset");
RS_STATIC_ASSERT(offsetof(rs_event_t, header) == 0, "event header offset");

/* ============================================================================
 * C ABI Unit Shim Helpers
 * ========================================================================== */

RS_EXTERN_C_BEGIN
RS_ASSUME_NONNULL_BEGIN

RS_API void rs_cshim_runtime_config_init(rs_runtime_config_t * RS_NONNULL config);
RS_API void rs_cshim_session_config_init(rs_session_config_t * RS_NONNULL config);
RS_API rs_error_t rs_cshim_validate_struct_header(
    const rs_struct_header_t * RS_NONNULL header,
    uint32_t min_required_size);

void rs_cshim_runtime_config_init(rs_runtime_config_t * RS_NONNULL config) {
    static const rs_struct_header_t kHeader = RS_STRUCT_HEADER_INIT(rs_runtime_config_t);
    if (!config) {
        return;
    }
    memset(config, 0, sizeof(*config));
    config->header = kHeader;
    config->transport_mode = RS_TRANSPORT_DIRECT;
    config->log_level = RS_LOG_WARN;
}

void rs_cshim_session_config_init(rs_session_config_t * RS_NONNULL config) {
    static const rs_struct_header_t kHeader = RS_STRUCT_HEADER_INIT(rs_session_config_t);
    if (!config) {
        return;
    }
    memset(config, 0, sizeof(*config));
    config->header = kHeader;
    config->heartbeat_interval_sec = 15u;
}

rs_error_t rs_cshim_validate_struct_header(
    const rs_struct_header_t * RS_NONNULL header,
    uint32_t min_required_size) {
    if (!header) {
        return RS_ERR_INVALID_ARG;
    }
    if (header->struct_size < min_required_size) {
        return RS_ERR_ABI_MISMATCH;
    }
    if (RS_ABI_VERSION_MAJOR_OF(header->abi_version) != RS_ABI_VERSION_MAJOR) {
        return RS_ERR_ABI_MISMATCH;
    }
    return RS_OK;
}

RS_ASSUME_NONNULL_END
RS_EXTERN_C_END
