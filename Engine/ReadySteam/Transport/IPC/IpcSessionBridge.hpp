// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Session/ProfileSession.hpp"
#include "Session/SessionManager.hpp"
#include "Session/SessionPort.hpp"
#include "IPC/IpcClient.hpp"
#include "IPC/IpcProtocol.hpp"
#include "IPC/IpcServer.hpp"

#include <ReadySteam/ReadySteam.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace readysteam::transport::ipc {

/// Server-side adapter binding an `IpcServer` to a `SessionManager`-owned `ProfileSession`.
/// Never forwards raw permanent refresh tokens over IPC (`allow_credentials = false`).
class IpcSessionDispatcher final : public std::enable_shared_from_this<IpcSessionDispatcher> {
public:
    static std::shared_ptr<IpcSessionDispatcher> create(
        std::shared_ptr<session::SessionManager> manager,
        session::ProfileSessionConfig config,
        IpcServer* server,
        rs_error_t* out_error = nullptr);

    ~IpcSessionDispatcher();

    IpcSessionDispatcher(const IpcSessionDispatcher&) = delete;
    IpcSessionDispatcher& operator=(const IpcSessionDispatcher&) = delete;

    void stop();
    std::shared_ptr<session::ProfileSession> session() const noexcept { return session_; }

private:
    explicit IpcSessionDispatcher(IpcServer* server, std::shared_ptr<session::SessionManager> manager);

    static void on_session_event(const rs_event_t* event, void* user_data);
    void handle_session_event(const rs_event_t* event);
    void handle_ipc_request(const std::shared_ptr<IpcRequestContext>& req);

    IpcServer* server_{nullptr};
    std::shared_ptr<session::SessionManager> manager_;
    std::shared_ptr<session::ProfileSession> session_;
    std::atomic<bool> stopping_{false};
};

/// Client-side `SessionPort` implementing `RS_TRANSPORT_IPC` over an `RDSM` authenticated `IpcClient`.
class IpcSessionClient final : public session::SessionPort, public std::enable_shared_from_this<IpcSessionClient> {
public:
    IpcSessionClient(
        session::ProfileSessionConfig config,
        std::array<uint8_t, kIpcSecretBytes> session_secret,
        const core::Logger* logger,
        rs_event_callback_t on_event,
        void* event_user_data);
    ~IpcSessionClient() override;

    IpcSessionClient(const IpcSessionClient&) = delete;
    IpcSessionClient& operator=(const IpcSessionClient&) = delete;

    /// Connects to `config_.ipc_socket_path` and completes the versioned `RDSM` Handshake.
    rs_error_t connect_and_handshake();

    void destroy() override;

    const std::array<uint8_t, 16>& profile_uuid() const noexcept override { return config_.profile_uuid; }
    const std::array<uint8_t, 16>& generation_uuid() const noexcept override { return config_.generation_uuid; }
    uint64_t current_epoch() const noexcept override { return session_epoch_.load(std::memory_order_acquire); }
    bool is_destroyed() const noexcept override { return destroying_.load(std::memory_order_acquire); }

    rs_error_t begin_qr_auth(
        const std::string& device_friendly_name,
        bool persistent_session,
        rs_request_id_t* out_req_id,
        rs_auth_callback_t cb,
        void* ctx) override;

    rs_error_t begin_credentials_auth(
        const std::string& username,
        core::SecretBuffer password,
        const std::string& device_friendly_name,
        bool persistent_session,
        rs_request_id_t* out_req_id,
        rs_auth_callback_t cb,
        void* ctx) override;

    rs_error_t select_guard_method(
        const std::string& challenge_id,
        rs_guard_method_t method) override;

    rs_error_t submit_guard_code(
        const std::string& challenge_id,
        const std::string& code,
        rs_request_id_t* out_req_id,
        rs_status_callback_t cb,
        void* ctx) override;

    rs_error_t connect_with_token(
        const std::string& username,
        core::SecretBuffer refresh_token,
        uint32_t login_id,
        uint32_t flags,
        rs_request_id_t* out_req_id,
        rs_connect_callback_t cb,
        void* ctx) override;

    rs_error_t reconnect(
        rs_request_id_t* out_req_id,
        rs_connect_callback_t cb,
        void* ctx) override;

    rs_error_t go_offline(
        rs_request_id_t* out_req_id,
        rs_status_callback_t cb,
        void* ctx) override;

    rs_error_t logout(
        bool forget_credentials,
        rs_request_id_t* out_req_id,
        rs_status_callback_t cb,
        void* ctx) override;

    rs_error_t cancel_request(rs_request_id_t req_id) override;

    rs_error_t get_snapshot(rs_session_snapshot_t** out_snapshot) override;

    rs_error_t fetch_library(
        bool paged,
        bool include_free_sub,
        bool include_played_free_games,
        uint32_t page_size,
        std::string language,
        rs_request_id_t* out_req_id,
        rs_library_callback_t cb,
        void* ctx) override;

    rs_error_t fetch_friends(
        uint32_t offset,
        uint32_t limit,
        rs_request_id_t* out_req_id,
        rs_friends_callback_t cb,
        void* ctx) override;

    rs_error_t set_presence(
        rs_persona_state_t persona_state,
        rs_request_id_t* out_req_id,
        rs_status_callback_t cb,
        void* ctx) override;

    rs_error_t fetch_catalog_details(
        rs_app_id_t app_id,
        bool bypass_cache,
        std::string language,
        rs_request_id_t* out_req_id,
        rs_catalog_callback_t cb,
        void* ctx) override;

    rs_error_t authorize_game(
        rs_app_id_t app_id,
        uint32_t flags,
        rs_request_id_t* out_req_id,
        rs_game_auth_callback_t cb,
        void* ctx) override;

    rs_error_t get_install_size_overview(
        rs_app_id_t app_id,
        rs_platform_t platform,
        std::string branch,
        std::string language,
        std::string architecture,
        rs_request_id_t* out_req_id,
        rs_install_plan_callback_t cb,
        void* ctx) override;

    rs_error_t build_install_plan(
        rs_app_id_t app_id,
        rs_platform_t platform,
        std::string branch,
        std::string language,
        std::string architecture,
        bool verify_depot_keys,
        rs_request_id_t* out_req_id,
        rs_install_plan_callback_t cb,
        void* ctx) override;

    rs_error_t set_persona_name(
        std::string display_name,
        rs_request_id_t* out_req_id,
        rs_social_mutation_callback_t cb,
        void* ctx) override;

    rs_error_t friend_action(
        rs_friend_action_t action,
        rs_steam_id_t target_steam_id,
        rs_request_id_t* out_req_id,
        rs_social_mutation_callback_t cb,
        void* ctx) override;

    rs_error_t get_privacy(
        rs_request_id_t* out_req_id,
        rs_privacy_callback_t cb,
        void* ctx) override;

    rs_error_t get_presence(
        rs_request_id_t* out_req_id,
        rs_presence_details_callback_t cb,
        void* ctx) override;

    rs_error_t chat_history(
        rs_steam_id_t peer_steam_id,
        rs_request_id_t* out_req_id,
        rs_chat_history_callback_t cb,
        void* ctx) override;

    rs_error_t chat_send(
        rs_steam_id_t peer_steam_id,
        std::string message_uuid,
        std::string text,
        rs_request_id_t* out_req_id,
        rs_chat_send_callback_t cb,
        void* ctx) override;

    rs_error_t request_rich_presence(
        rs_steam_id_t peer_steam_id,
        rs_request_id_t* out_req_id,
        rs_status_callback_t cb,
        void* ctx) override;

    rs_error_t get_game_join_state(
        rs_app_id_t app_id,
        rs_request_id_t* out_req_id,
        rs_join_state_callback_t cb,
        void* ctx) override;

    rs_error_t invite_to_game(
        rs_steam_id_t peer_steam_id,
        rs_app_id_t app_id,
        rs_request_id_t* out_req_id,
        rs_status_callback_t cb,
        void* ctx) override;

    rs_error_t prepare_join(
        std::string invite_id,
        rs_request_id_t* out_req_id,
        rs_prepare_join_callback_t cb,
        void* ctx) override;

    rs_error_t dismiss_invite(
        std::string invite_id,
        rs_request_id_t* out_req_id,
        rs_status_callback_t cb,
        void* ctx) override;

    rs_error_t fetch_achievements(
        rs_app_id_t app_id,
        uint32_t offset,
        uint32_t limit,
        bool refresh,
        std::string language,
        rs_request_id_t* out_req_id,
        rs_achievements_callback_t cb,
        void* ctx) override;

    rs_error_t cloud_list(
        rs_app_id_t app_id,
        uint32_t offset,
        rs_request_id_t* out_req_id,
        rs_cloud_list_callback_t cb,
        void* ctx,
        rs_steam_id_t expected_account = 0) override;

    rs_error_t cloud_download(
        rs_app_id_t app_id,
        uint32_t offset,
        std::string name,
        std::string expected_sha1_hex,
        std::string destination_path,
        rs_request_id_t* out_req_id,
        rs_cloud_transfer_callback_t cb,
        void* ctx,
        rs_steam_id_t expected_account = 0) override;

    rs_error_t cloud_upload(
        rs_app_id_t app_id,
        uint32_t offset,
        std::string name,
        std::string expected_remote_sha1_hex,
        std::string source_path,
        std::string backup_path,
        rs_request_id_t* out_req_id,
        rs_cloud_transfer_callback_t cb,
        void* ctx,
        rs_steam_id_t expected_account = 0) override;

private:
    using ExtensionCompletion =
        std::function<void(rs_request_id_t, const rs_result_info_t&, std::span<const uint8_t>)>;
    rs_error_t submit_extension(
        IpcMsgType type,
        std::span<const uint8_t> payload,
        rs_request_id_t* out_req_id,
        ExtensionCompletion completion);
    using RequestCompletion =
        std::function<void(rs_request_id_t, const rs_result_info_t&, std::span<const uint8_t>, bool)>;
    rs_error_t submit_request(IpcMsgType type, std::span<const uint8_t> payload,
        rs_request_id_t* out_req_id, RequestCompletion completion, bool streamed, bool epoch_bound);
    rs_error_t submit_connection(IpcMsgType type, std::span<const uint8_t> payload, rs_request_id_t* out,
        rs_connect_callback_t callback, void* context);
    rs_error_t submit_status(IpcMsgType type, std::span<const uint8_t> payload, rs_request_id_t* out,
        rs_status_callback_t callback, void* context, bool epoch_bound);
    rs_error_t request_install_plan(
        IpcMsgType type, rs_app_id_t app, rs_platform_t platform, std::string branch,
        std::string language, std::string architecture, bool verify, rs_request_id_t* out,
        rs_install_plan_callback_t callback, void* context);
    rs_request_id_t allocate_req_id() noexcept;
    void untrack_request(rs_request_id_t public_id);
    void handle_remote_event(uint32_t msg_type, uint64_t session_epoch, std::span<const uint8_t> payload);
    void handle_remote_disconnect(rs_error_t reason);
    void invoke_callback_guarded(const std::function<void()>& fn);

    session::ProfileSessionConfig config_;
    std::array<uint8_t, kIpcSecretBytes> secret_{};
    const core::Logger* logger_{nullptr};
    rs_event_callback_t on_event_{nullptr};
    void* event_user_data_{nullptr};

    std::unique_ptr<IpcClient> client_;
    uint32_t features_{0};
    std::atomic<uint64_t> session_epoch_{1};
    std::atomic<uint64_t> event_sequence_{0};
    std::atomic<rs_request_id_t> next_request_id_{1};
    std::atomic<rs_request_id_t> auth_request_id_{RS_REQUEST_ID_INVALID};
    std::atomic<bool> destroying_{false};

    std::mutex req_mutex_;
    std::unordered_map<rs_request_id_t, uint64_t> active_ipc_ids_;

    std::mutex cb_mutex_;
    std::condition_variable cb_cv_;
    size_t active_callbacks_{0};
    std::unordered_map<std::thread::id, size_t> active_callback_threads_;
};

} // namespace readysteam::transport::ipc
