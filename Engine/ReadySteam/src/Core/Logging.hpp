// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <ReadySteam/ReadySteamTypes.h>

#include <atomic>
#include <mutex>
#include <string>
#include <string_view>

namespace readysteam::core {

class Logger final {
public:
    Logger() = default;
    ~Logger() = default;

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    void configure(rs_log_level_t level, rs_log_callback_t callback, void* user_data) noexcept;
    void set_level(rs_log_level_t level) noexcept;
    rs_log_level_t level() const noexcept;

    void log(rs_log_level_t level, std::string_view subsystem, std::string_view message) const noexcept;

    void error(std::string_view subsystem, std::string_view message) const noexcept {
        log(RS_LOG_ERROR, subsystem, message);
    }
    void warn(std::string_view subsystem, std::string_view message) const noexcept {
        log(RS_LOG_WARN, subsystem, message);
    }
    void info(std::string_view subsystem, std::string_view message) const noexcept {
        log(RS_LOG_INFO, subsystem, message);
    }
    void debug(std::string_view subsystem, std::string_view message) const noexcept {
        log(RS_LOG_DEBUG, subsystem, message);
    }

    static std::string redact_message(std::string_view message);
    static std::string redact_url(std::string_view url);

private:
    mutable std::mutex mutex_;
    std::atomic<rs_log_level_t> level_{RS_LOG_WARN};
    rs_log_callback_t callback_{nullptr};
    void* user_data_{nullptr};
};

} // namespace readysteam::core
