// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_STEAM_H
#define READY_STEAM_H

#include <ReadySteam/ReadySteamVersion.h>
#include <ReadySteam/ReadySteamTypes.h>
#include <ReadySteam/ReadySteamEvents.h>

RS_EXTERN_C_BEGIN
RS_ASSUME_NONNULL_BEGIN

/* ============================================================================
 * Version & Diagnostics
 * ========================================================================== */

RS_API uint32_t rs_abi_version(void);
RS_API const char * RS_NONNULL rs_version_string(void);
RS_API const char * RS_NONNULL rs_error_string(rs_error_t error);

/* ============================================================================
 * Runtime & Session Lifecycle
 * ========================================================================== */

RS_API rs_error_t rs_runtime_create(
    const rs_runtime_config_t * RS_NONNULL config,
    rs_runtime_t RS_NULLABLE * RS_NONNULL out_runtime);

RS_API void rs_runtime_destroy(rs_runtime_t RS_NULLABLE runtime);

RS_API rs_error_t rs_session_create(
    rs_runtime_t RS_NONNULL runtime,
    const rs_session_config_t * RS_NONNULL config,
    rs_event_callback_t RS_NULLABLE on_event,
    void * RS_NULLABLE user_data,
    rs_session_t RS_NULLABLE * RS_NONNULL out_session);

RS_API rs_error_t rs_session_create_ipc(
    rs_runtime_t RS_NONNULL runtime,
    const rs_session_config_t * RS_NONNULL config,
    const uint8_t * RS_NONNULL ipc_secret,
    uint32_t ipc_secret_len,
    rs_event_callback_t RS_NULLABLE on_event,
    void * RS_NULLABLE user_data,
    rs_session_t RS_NULLABLE * RS_NONNULL out_session);

RS_API void rs_session_destroy(rs_session_t RS_NULLABLE session);

/* ============================================================================
 * Authentication, Connection & Cancellation
 * ========================================================================== */

RS_API rs_error_t rs_auth_begin_qr(
    rs_session_t RS_NONNULL session,
    const rs_auth_qr_request_t * RS_NONNULL req,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_auth_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_auth_begin_credentials(
    rs_session_t RS_NONNULL session,
    const rs_auth_credentials_request_t * RS_NONNULL req,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_auth_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

/* Select an alternative offered by Steam for a live password challenge.
 * RS_OK queues a method change on this request. Wait for the replacement
 * GUARD_CHALLENGE (new challenge_id) before submitting a code. */
RS_API rs_error_t rs_auth_select_guard_method(
    rs_session_t RS_NONNULL session,
    const char * RS_NONNULL challenge_id,
    rs_guard_method_t method);

RS_API rs_error_t rs_auth_submit_guard_code(
    rs_session_t RS_NONNULL session,
    const rs_auth_guard_request_t * RS_NONNULL req,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_status_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_session_connect(
    rs_session_t RS_NONNULL session,
    const rs_connect_request_t * RS_NONNULL req,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_connect_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_session_reconnect(
    rs_session_t RS_NONNULL session,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_connect_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_session_go_offline(
    rs_session_t RS_NONNULL session,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_status_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_session_logout(
    rs_session_t RS_NONNULL session,
    bool forget_credentials,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_status_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_request_cancel(
    rs_session_t RS_NONNULL session,
    rs_request_id_t req_id);

/* ============================================================================
 * Session Snapshot
 * ========================================================================== */

RS_API rs_error_t rs_session_get_snapshot(
    rs_session_t RS_NONNULL session,
    rs_session_snapshot_t * RS_NULLABLE * RS_NONNULL out_snapshot);

/* ============================================================================
 * Library, Licensing, Public Catalog & Install Planning
 * ========================================================================== */

RS_API rs_error_t rs_library_fetch(
    rs_session_t RS_NONNULL session,
    const rs_library_fetch_request_t * RS_NONNULL req,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_library_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_catalog_fetch_details(
    rs_session_t RS_NONNULL session,
    const rs_catalog_details_request_t * RS_NONNULL req,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_catalog_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_licensing_authorize_game(
    rs_session_t RS_NONNULL session,
    const rs_game_auth_request_t * RS_NONNULL req,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_game_auth_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_content_get_install_size_overview(
    rs_session_t RS_NONNULL session,
    const rs_install_plan_request_t * RS_NONNULL req,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_install_plan_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_content_build_install_plan(
    rs_session_t RS_NONNULL session,
    const rs_install_plan_request_t * RS_NONNULL req,
    bool verify_depot_keys,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_install_plan_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

/* Progress and terminal JSON are callback-scoped. The terminal callback is
 * delivered once, after cancellation has stopped the worker and any staging
 * work has drained. Content installation currently requires Direct transport. */
typedef void (*rs_content_install_progress_callback_t)(
    rs_request_id_t request_id,
    const rs_content_install_progress_t * RS_NONNULL progress,
    void * RS_NULLABLE user_data);
typedef void (*rs_content_install_callback_t)(
    rs_request_id_t request_id,
    const rs_result_info_t * RS_NONNULL result,
    const char * RS_NULLABLE json,
    size_t json_size,
    void * RS_NULLABLE user_data);

RS_API rs_error_t rs_content_install(
    rs_session_t RS_NONNULL session,
    const rs_content_install_request_t * RS_NONNULL request,
    rs_request_id_t * RS_NONNULL out_request_id,
    rs_content_install_progress_callback_t RS_NULLABLE progress,
    void * RS_NULLABLE progress_user_data,
    rs_content_install_callback_t RS_NONNULL completion,
    void * RS_NULLABLE completion_user_data);


/* ============================================================================
 * Social & Achievements
 * ========================================================================== */

RS_API rs_error_t rs_friends_fetch(
    rs_session_t RS_NONNULL session,
    const rs_friends_fetch_request_t * RS_NONNULL req,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_friends_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_social_set_presence(
    rs_session_t RS_NONNULL session,
    rs_persona_state_t persona_state,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_status_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_social_set_persona_name(
    rs_session_t RS_NONNULL session,
    const char * RS_NONNULL display_name,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_social_mutation_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_social_friend_action(
    rs_session_t RS_NONNULL session,
    rs_friend_action_t action,
    rs_steam_id_t target_steam_id,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_social_mutation_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_social_get_privacy(
    rs_session_t RS_NONNULL session,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_privacy_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_social_get_presence(
    rs_session_t RS_NONNULL session,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_presence_details_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_social_chat_history(
    rs_session_t RS_NONNULL session,
    rs_steam_id_t peer_steam_id,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_chat_history_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_social_chat_send(
    rs_session_t RS_NONNULL session,
    const rs_chat_send_request_t * RS_NONNULL req,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_chat_send_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_social_request_rich_presence(
    rs_session_t RS_NONNULL session,
    rs_steam_id_t peer_steam_id,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_status_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_social_get_game_join_state(
    rs_session_t RS_NONNULL session,
    rs_app_id_t app_id,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_join_state_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_social_invite_to_game(
    rs_session_t RS_NONNULL session,
    rs_steam_id_t peer_steam_id,
    rs_app_id_t app_id,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_status_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_social_prepare_join(
    rs_session_t RS_NONNULL session,
    const char * RS_NONNULL invite_id,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_prepare_join_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_social_dismiss_invite(
    rs_session_t RS_NONNULL session,
    const char * RS_NONNULL invite_id,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_status_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_achievements_fetch(
    rs_session_t RS_NONNULL session,
    const rs_achievements_request_t * RS_NONNULL req,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_achievements_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

/* ============================================================================
 * Steam Cloud
 * ========================================================================== */

RS_API rs_error_t rs_cloud_list(
    rs_session_t RS_NONNULL session,
    const rs_cloud_list_request_t * RS_NONNULL req,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_cloud_list_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_cloud_download(
    rs_session_t RS_NONNULL session,
    const rs_cloud_download_request_t * RS_NONNULL req,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_cloud_transfer_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

RS_API rs_error_t rs_cloud_upload(
    rs_session_t RS_NONNULL session,
    const rs_cloud_upload_request_t * RS_NONNULL req,
    rs_request_id_t * RS_NONNULL out_req_id,
    rs_cloud_transfer_callback_t RS_NONNULL cb,
    void * RS_NULLABLE ctx);

/* ============================================================================
 * Explicit Memory Destructors
 * ========================================================================== */

RS_API void rs_string_free(char * RS_NULLABLE str);
RS_API void rs_session_snapshot_free(rs_session_snapshot_t * RS_NULLABLE snapshot);
RS_API void rs_friends_snapshot_free(rs_friends_snapshot_t * RS_NULLABLE snapshot);
RS_API void rs_library_snapshot_free(rs_library_snapshot_t * RS_NULLABLE snapshot);
RS_API void rs_catalog_details_free(rs_catalog_details_t * RS_NULLABLE details);
RS_API void rs_install_plan_free(rs_install_plan_t * RS_NULLABLE plan);
RS_API void rs_chat_history_free(rs_chat_history_t * RS_NULLABLE history);
RS_API void rs_achievements_page_free(rs_achievements_page_t * RS_NULLABLE page);
RS_API void rs_cloud_list_result_free(rs_cloud_list_result_t * RS_NULLABLE list_result);

RS_ASSUME_NONNULL_END
RS_EXTERN_C_END

#endif /* READY_STEAM_H */
