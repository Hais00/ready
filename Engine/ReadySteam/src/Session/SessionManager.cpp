// SPDX-License-Identifier: GPL-3.0-only
#include "Session/SessionManager.hpp"

#include <cstring>
#include <vector>

namespace readysteam::session {

size_t SessionManager::ProfileKeyHash::operator()(const ProfileKey& k) const noexcept {
    uint64_t h1 = 14695981039346656037ULL;
    for (uint8_t b : k.profile_uuid) {
        h1 ^= b;
        h1 *= 1099511628211ULL;
    }
    for (uint8_t b : k.generation_uuid) {
        h1 ^= b;
        h1 *= 1099511628211ULL;
    }
    return static_cast<size_t>(h1);
}

SessionManager::SessionManager(
    RuntimeConfig config,
    rs_log_level_t log_level,
    rs_log_callback_t log_callback,
    void* log_user_data)
    : config_(std::move(config)),
      directory_(&logger_) {
    logger_.configure(log_level, log_callback, log_user_data);
}

SessionManager::~SessionManager() {
    shutdown();
}

void SessionManager::shutdown() {
    std::vector<std::shared_ptr<SessionPort>> to_destroy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shutting_down_ = true;
        to_destroy.reserve(sessions_.size());
        for (auto& [key, sess] : sessions_) {
            to_destroy.push_back(std::move(sess));
        }
        sessions_.clear();
    }
    for (auto& sess : to_destroy) {
        if (sess) {
            sess->destroy();
        }
    }
    logger_.configure(RS_LOG_NONE, nullptr, nullptr);
}

rs_error_t SessionManager::create_session(
    ProfileSessionConfig config,
    rs_event_callback_t on_event,
    void* user_data,
    std::shared_ptr<ProfileSession>& out_session) {
    out_session.reset();
    if (config.device_friendly_name.empty()) {
        config.device_friendly_name = config_.device_friendly_name;
    }

    const ProfileKey key{config.profile_uuid, config.generation_uuid};
    std::shared_ptr<ProfileSession> created;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutting_down_) {
            return RS_ERR_NOT_INITIALIZED;
        }
        if (sessions_.find(key) != sessions_.end()) {
            return RS_ERR_BUSY;
        }
        created = std::make_shared<ProfileSession>(
            std::move(config),
            &directory_,
            &logger_,
            on_event,
            user_data);
        sessions_.emplace(key, created);
    }

    created->initialize();
    out_session = std::move(created);
    return RS_OK;
}

rs_error_t SessionManager::register_session(const std::shared_ptr<SessionPort>& session) {
    if (!session) {
        return RS_ERR_INVALID_ARG;
    }
    const ProfileKey key{session->profile_uuid(), session->generation_uuid()};
    std::lock_guard<std::mutex> lock(mutex_);
    if (shutting_down_) {
        return RS_ERR_NOT_INITIALIZED;
    }
    if (sessions_.find(key) != sessions_.end()) {
        return RS_ERR_BUSY;
    }
    sessions_.emplace(key, session);
    return RS_OK;
}

void SessionManager::destroy_session(const std::shared_ptr<SessionPort>& session) {
    if (!session) {
        return;
    }
    const ProfileKey key{session->profile_uuid(), session->generation_uuid()};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sessions_.find(key);
        if (it != sessions_.end() && it->second == session) {
            sessions_.erase(it);
        }
    }
    session->destroy();
}

} // namespace readysteam::session
