// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Networking/CMDirectory.hpp"
#include "Session/ProfileSession.hpp"

#include <ReadySteam/ReadySteam.h>

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace readysteam::session {

struct RuntimeConfig {
    std::string data_root_path;
    std::string device_friendly_name{"Ready for macOS"};
    rs_transport_mode_t transport_mode{RS_TRANSPORT_DIRECT};
    uint32_t flags{0};
};

class SessionManager final {
public:
    explicit SessionManager(
        RuntimeConfig config,
        rs_log_level_t log_level = RS_LOG_WARN,
        rs_log_callback_t log_callback = nullptr,
        void* log_user_data = nullptr);
    ~SessionManager();

    SessionManager(const SessionManager&) = delete;
    SessionManager& operator=(const SessionManager&) = delete;

    void shutdown();

    rs_error_t create_session(
        ProfileSessionConfig config,
        rs_event_callback_t on_event,
        void* user_data,
        std::shared_ptr<ProfileSession>& out_session);

    rs_error_t register_session(const std::shared_ptr<SessionPort>& session);

    void destroy_session(const std::shared_ptr<SessionPort>& session);

    const core::Logger* logger() const noexcept { return &logger_; }
    const RuntimeConfig& config() const noexcept { return config_; }

private:
    struct ProfileKey {
        std::array<uint8_t, 16> profile_uuid;
        std::array<uint8_t, 16> generation_uuid;

        bool operator==(const ProfileKey& other) const noexcept {
            return profile_uuid == other.profile_uuid && generation_uuid == other.generation_uuid;
        }
    };

    struct ProfileKeyHash {
        size_t operator()(const ProfileKey& k) const noexcept;
    };

    RuntimeConfig config_;
    core::Logger logger_;
    networking::CMDirectory directory_;

    std::mutex mutex_;
    bool shutting_down_{false};
    std::unordered_map<ProfileKey, std::shared_ptr<SessionPort>, ProfileKeyHash> sessions_;
};

} // namespace readysteam::session
