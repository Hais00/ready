// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Achievements/AchievementService.hpp"
#include "Authentication/AuthTypes.hpp"
#include "Authentication/GuardChallenge.hpp"
#include "Authentication/TokenLifecycle.hpp"
#include "Cloud/CloudService.hpp"
#include "ContentProvider/ContentInstall.hpp"
#include "ContentProvider/InstallSizePlanner.hpp"
#include "Core/Crypto.hpp"
#include "Core/Logging.hpp"
#include "Library/LibraryAggregator.hpp"
#include "Library/OwnedGames.hpp"
#include "Library/PICSBasic.hpp"
#include "Library/PICSCache.hpp"
#include "Library/PublicCatalogHTTP.hpp"
#include "Licensing/LicenseList.hpp"
#include "Licensing/PackageEntitlements.hpp"
#include "Networking/CMDirectory.hpp"
#include "Networking/HttpClient.hpp"
#include "Networking/SteamCMClient.hpp"
#include "Session/SessionPort.hpp"
#include "Social/ChatService.hpp"
#include "Social/FriendsBasic.hpp"
#include "Social/GameInvites.hpp"
#include "Social/PrivacySettings.hpp"
#include "Social/RichPresence.hpp"
#include "Social/SocialConfirmation.hpp"

#if defined(__APPLE__)
#  include "Darwin/DarwinPowerObserver.hpp"
#endif

#include <ReadySteam/ReadySteam.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace readysteam::session {

struct ProfileSessionConfig {
    std::array<uint8_t, 16> profile_uuid{};
    std::array<uint8_t, 16> generation_uuid{};
    uint32_t login_id{0};
    uint32_t heartbeat_interval_sec{15};
    uint32_t request_timeout_sec{30};
    uint32_t flags{0};
    std::string device_friendly_name{"Ready for macOS"};
    std::string cache_dir_path;
    std::string ipc_socket_path;
};

struct ActiveRequest {
    rs_request_id_t id{RS_REQUEST_ID_INVALID};
    std::atomic<bool> cancel_flag{false};
    std::atomic<bool> delivered{false};
    std::function<void()> on_cancel;
    std::function<void(rs_error_t)> deliver_cancelled;
    // Content execution must drain staging and progress before delivering
    // its terminal callback, even when teardown is invoked from progress.
    bool worker_owns_terminal{false};
};

class ProfileSession final : public SessionPort, public std::enable_shared_from_this<ProfileSession> {
public:
    ProfileSession(
        ProfileSessionConfig config,
        networking::CMDirectory* shared_directory,
        const core::Logger* logger,
        rs_event_callback_t on_event,
        void* event_user_data);
    ~ProfileSession() override;

    ProfileSession(const ProfileSession&) = delete;
    ProfileSession& operator=(const ProfileSession&) = delete;

    void initialize();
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

    rs_error_t content_install(
        content::ContentInstallRequest request,
        rs_request_id_t* out_req_id,
        rs_content_install_progress_callback_t progress,
        void* progress_ctx,
        rs_content_install_callback_t completion,
        void* completion_ctx);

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

    static rs_library_snapshot_t* allocate_library_snapshot(
        const library::LibraryPageModel& page,
        const std::vector<content::PlatformOverview>* size_overviews = nullptr);
    static rs_friends_snapshot_t* allocate_friends_snapshot(
        const std::vector<social::FriendRecord>& friends,
        uint32_t total_count,
        uint32_t offset,
        uint32_t next_offset,
        bool has_more);
    static rs_catalog_details_t* allocate_catalog_details(const library::CatalogDetailsModel& model);
    static rs_chat_history_t* allocate_chat_history(const social::ChatHistoryResult& res);
    static rs_achievements_page_t* allocate_achievements_page(const achievements::AchievementsPageResult& res);
    static rs_cloud_list_result_t* allocate_cloud_list_result(const cloud::CloudListResult& res);

    static void free_library_snapshot(rs_library_snapshot_t* snapshot) noexcept;
    static void free_friends_snapshot(rs_friends_snapshot_t* snapshot) noexcept;
    static void free_session_snapshot(rs_session_snapshot_t* snapshot) noexcept;
    static void free_install_plan(rs_install_plan_t* plan) noexcept;
    static void free_catalog_details(rs_catalog_details_t* details) noexcept;
    static void free_chat_history(rs_chat_history_t* history) noexcept;
    static void free_achievements_page(rs_achievements_page_t* page) noexcept;
    static void free_cloud_list_result(rs_cloud_list_result_t* list_result) noexcept;

private:
    struct StoredCredentials {
        std::string username;
        core::SecretBuffer refresh_token;
        std::string guard_data;
        bool valid{false};
    };

    struct PendingGuardState {
        rs_request_id_t request_id{RS_REQUEST_ID_INVALID};
        std::chrono::steady_clock::time_point deadline{};
        std::string code;
        bool announce{false};
    };

    struct WorkerSlot {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> finished;
    };

    void handle_cm_connected();
    void handle_cm_disconnected(bool user_initiated);
    void handle_cm_packet(const protocol::DecodedPacket& pkt);

    void apply_logoff(core::EResult eresult, bool rejected_logon);
    void start_reconnect_locked(bool immediate_first = false);
    void stop_reconnect_locked();
    void reconnect_loop(uint64_t expected_epoch, std::shared_ptr<std::atomic<bool>> cancel_token, bool immediate_first);
    void heartbeat_loop();

#if defined(__APPLE__)
    void handle_will_sleep();
    void handle_did_wake();
#endif

    struct LogonOutcome {
        rs_error_t error{RS_OK};
        core::EResult steam_eresult{core::EResult::Invalid};
        std::string detail_code;
    };

    LogonOutcome perform_cm_logon(
        const std::string& username,
        const core::SecretBuffer& refresh_token,
        uint32_t login_id,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout);

    bool send_persona_status(rs_persona_state_t state);
    void emit_event(rs_event_t& ev);
    void emit_state_event(
        rs_connection_state_t state,
        rs_conn_result_context_t ctx,
        uint32_t steam_eresult,
        bool invalidate_credentials,
        double retry_after_sec,
        std::string_view reason);
    void emit_persona_event();
    void emit_friends_event(bool incremental, const std::vector<social::FriendRecord>& friends);
    void emit_playing_session_event(bool blocked, uint32_t app_id);
    void emit_chat_message_event(const social::ChatMessageRecord& msg);
    void emit_chat_typing_event(uint64_t friend_steam_id);
    void emit_game_invite_event(const social::GameInviteRecord& invite);
    void emit_rich_presence_event(const social::RichPresenceEntry& entry);

    void reset_session_services(bool clear_persistent_caches);
    bool is_confirmed_friend(uint64_t steam_id) const;
    rs_error_t require_online_epoch(uint64_t& out_epoch, uint64_t& out_steam_id) const;
    bool is_current_online_epoch(uint64_t epoch, uint64_t steam_id) const noexcept;

    std::shared_ptr<ActiveRequest> create_request(std::function<void(rs_error_t)> deliver_cancelled);
    bool claim_delivery(const std::shared_ptr<ActiveRequest>& req);
    void erase_request(rs_request_id_t id);

    bool spawn_worker(std::function<void()> task);
    void invoke_callback_guarded(const std::function<void()>& fn);
    void set_state_locked(rs_connection_state_t next_state, std::string_view reason);

    static std::vector<uint8_t> build_anonymized_machine_id();
    static rs_account_info_t to_c_account(const social::SelfPersonaState& self);
    static rs_friend_info_t to_c_friend(const social::FriendRecord& rec);

    ProfileSessionConfig config_;
    const core::Logger* logger_{nullptr};
    networking::HttpClient http_client_;
    networking::SteamCMClient cm_client_;
    licensing::LicenseList license_list_;
    licensing::EntitlementCache entitlement_cache_;
    library::PICSBasic pics_;
    library::PICSCache pics_cache_;
    library::PublicCatalogHTTP public_catalog_;
    social::FriendsBasic friends_;
    social::SocialConfirmation social_confirmation_;
    social::ChatService chat_service_;
    social::RichPresence rich_presence_;
    social::GameInvites game_invites_;
    achievements::AchievementService achievement_service_;
    cloud::CloudService cloud_service_;
    std::vector<uint8_t> machine_id_;
    uint32_t default_login_id_{1};

    std::mutex event_cb_mutex_;
    rs_event_callback_t on_event_{nullptr};
    void* event_user_data_{nullptr};

    mutable std::mutex state_mutex_;
    rs_connection_state_t state_{RS_CONN_OFFLINE};
    rs_conn_result_context_t result_context_{RS_CONN_CTX_NONE};
    uint32_t last_steam_eresult_{0};
    double retry_after_sec_{0.0};
    std::string reason_{"not_connected"};
    StoredCredentials credentials_;
    auth::ManagedTokenState token_state_;
    bool automatic_restart_suppressed_{true};
    bool was_online_before_sleep_{false};
    bool has_playing_session_{false};
    bool playing_blocked_{true};
    uint32_t playing_app_id_{0};

    std::mutex lifecycle_mutex_;

    std::atomic<uint64_t> session_epoch_{1};
    std::atomic<uint64_t> event_sequence_{0};
    std::atomic<rs_request_id_t> next_request_id_{1};
    std::atomic<bool> destroying_{false};

    std::mutex requests_mutex_;
    std::unordered_map<rs_request_id_t, std::shared_ptr<ActiveRequest>> active_requests_;

    std::mutex guard_mutex_;
    std::condition_variable guard_cv_;
    PendingGuardState pending_guard_;
    auth::GuardChallengeStateMachine guard_sm_;

    std::mutex logon_mutex_;
    std::condition_variable logon_cv_;
    bool logon_waiting_{false};
    bool logon_done_{false};
    core::EResult logon_eresult_{core::EResult::Invalid};

    std::mutex reconnect_mutex_;
    std::condition_variable reconnect_cv_;
    std::shared_ptr<std::atomic<bool>> reconnect_cancel_;
    std::thread reconnect_thread_;

    std::mutex heartbeat_mutex_;
    std::condition_variable heartbeat_cv_;
    std::thread heartbeat_thread_;
    bool heartbeat_stop_{false};

    std::mutex worker_mutex_;
    std::condition_variable worker_cv_;
    std::vector<WorkerSlot> workers_;
    size_t active_workers_{0};
    size_t active_callbacks_{0};
    std::unordered_map<std::thread::id, size_t> active_callback_threads_;
    std::unordered_set<std::thread::id> active_worker_threads_;

#if defined(__APPLE__)
    platform::darwin::DarwinPowerObserver power_observer_;
#endif
};

} // namespace readysteam::session
