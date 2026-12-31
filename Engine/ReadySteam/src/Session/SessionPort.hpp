// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Crypto.hpp"

#include <ReadySteam/ReadySteam.h>

#include <array>
#include <cstdint>
#include <string>

namespace readysteam::session {

/// Transport-independent session interface shared by in-process `ProfileSession`
/// and out-of-process `IpcSessionClient` (`RS_TRANSPORT_IPC`).
class SessionPort {
public:
    virtual ~SessionPort() = default;

    virtual void destroy() = 0;

    virtual const std::array<uint8_t, 16>& profile_uuid() const noexcept = 0;
    virtual const std::array<uint8_t, 16>& generation_uuid() const noexcept = 0;
    virtual uint64_t current_epoch() const noexcept = 0;
    virtual bool is_destroyed() const noexcept = 0;

    virtual rs_error_t begin_qr_auth(
        const std::string& device_friendly_name,
        bool persistent_session,
        rs_request_id_t* out_req_id,
        rs_auth_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t begin_credentials_auth(
        const std::string& username,
        core::SecretBuffer password,
        const std::string& device_friendly_name,
        bool persistent_session,
        rs_request_id_t* out_req_id,
        rs_auth_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t select_guard_method(
        const std::string& challenge_id,
        rs_guard_method_t method) = 0;

    virtual rs_error_t submit_guard_code(
        const std::string& challenge_id,
        const std::string& code,
        rs_request_id_t* out_req_id,
        rs_status_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t connect_with_token(
        const std::string& username,
        core::SecretBuffer refresh_token,
        uint32_t login_id,
        uint32_t flags,
        rs_request_id_t* out_req_id,
        rs_connect_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t reconnect(
        rs_request_id_t* out_req_id,
        rs_connect_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t go_offline(
        rs_request_id_t* out_req_id,
        rs_status_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t logout(
        bool forget_credentials,
        rs_request_id_t* out_req_id,
        rs_status_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t cancel_request(rs_request_id_t req_id) = 0;

    virtual rs_error_t get_snapshot(rs_session_snapshot_t** out_snapshot) = 0;

    virtual rs_error_t fetch_library(
        bool paged,
        bool include_free_sub,
        bool include_played_free_games,
        uint32_t page_size,
        std::string language,
        rs_request_id_t* out_req_id,
        rs_library_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t fetch_friends(
        uint32_t offset,
        uint32_t limit,
        rs_request_id_t* out_req_id,
        rs_friends_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t set_presence(
        rs_persona_state_t persona_state,
        rs_request_id_t* out_req_id,
        rs_status_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t fetch_catalog_details(
        rs_app_id_t app_id,
        bool bypass_cache,
        std::string language,
        rs_request_id_t* out_req_id,
        rs_catalog_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t authorize_game(
        rs_app_id_t app_id,
        uint32_t flags,
        rs_request_id_t* out_req_id,
        rs_game_auth_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t get_install_size_overview(
        rs_app_id_t app_id,
        rs_platform_t platform,
        std::string branch,
        std::string language,
        std::string architecture,
        rs_request_id_t* out_req_id,
        rs_install_plan_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t build_install_plan(
        rs_app_id_t app_id,
        rs_platform_t platform,
        std::string branch,
        std::string language,
        std::string architecture,
        bool verify_depot_keys,
        rs_request_id_t* out_req_id,
        rs_install_plan_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t set_persona_name(
        std::string display_name,
        rs_request_id_t* out_req_id,
        rs_social_mutation_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t friend_action(
        rs_friend_action_t action,
        rs_steam_id_t target_steam_id,
        rs_request_id_t* out_req_id,
        rs_social_mutation_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t get_privacy(
        rs_request_id_t* out_req_id,
        rs_privacy_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t get_presence(
        rs_request_id_t* out_req_id,
        rs_presence_details_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t chat_history(
        rs_steam_id_t peer_steam_id,
        rs_request_id_t* out_req_id,
        rs_chat_history_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t chat_send(
        rs_steam_id_t peer_steam_id,
        std::string message_uuid,
        std::string text,
        rs_request_id_t* out_req_id,
        rs_chat_send_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t request_rich_presence(
        rs_steam_id_t peer_steam_id,
        rs_request_id_t* out_req_id,
        rs_status_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t get_game_join_state(
        rs_app_id_t app_id,
        rs_request_id_t* out_req_id,
        rs_join_state_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t invite_to_game(
        rs_steam_id_t peer_steam_id,
        rs_app_id_t app_id,
        rs_request_id_t* out_req_id,
        rs_status_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t prepare_join(
        std::string invite_id,
        rs_request_id_t* out_req_id,
        rs_prepare_join_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t dismiss_invite(
        std::string invite_id,
        rs_request_id_t* out_req_id,
        rs_status_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t fetch_achievements(
        rs_app_id_t app_id,
        uint32_t offset,
        uint32_t limit,
        bool refresh,
        std::string language,
        rs_request_id_t* out_req_id,
        rs_achievements_callback_t cb,
        void* ctx) = 0;

    virtual rs_error_t cloud_list(
        rs_app_id_t app_id,
        uint32_t offset,
        rs_request_id_t* out_req_id,
        rs_cloud_list_callback_t cb,
        void* ctx,
        rs_steam_id_t expected_account = 0) = 0;

    virtual rs_error_t cloud_download(
        rs_app_id_t app_id,
        uint32_t offset,
        std::string name,
        std::string expected_sha1_hex,
        std::string destination_path,
        rs_request_id_t* out_req_id,
        rs_cloud_transfer_callback_t cb,
        void* ctx,
        rs_steam_id_t expected_account = 0) = 0;

    virtual rs_error_t cloud_upload(
        rs_app_id_t app_id,
        uint32_t offset,
        std::string name,
        std::string expected_remote_sha1_hex,
        std::string source_path,
        std::string backup_path,
        rs_request_id_t* out_req_id,
        rs_cloud_transfer_callback_t cb,
        void* ctx,
        rs_steam_id_t expected_account = 0) = 0;
};

} // namespace readysteam::session
