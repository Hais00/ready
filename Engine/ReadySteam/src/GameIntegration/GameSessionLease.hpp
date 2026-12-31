// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <ReadySteam/ReadySteamVersion.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace readysteam::game_integration {

// Tracks genuine provider connection lifetime and parking transitions without
// replaying tokens or overriding server rejections.
class RS_API ConnectionLifetimeStateMachine final {
public:
    static constexpr int64_t kReconnectBudgetMs = 90000;

    static constexpr int32_t kStopNone = 0;
    static constexpr int32_t kStopParentEof = 1;
    static constexpr int32_t kStopMessageLoopQuit = 2;
    static constexpr int32_t kStopCallbackGuardsFailed = 3;
    static constexpr int32_t kStopServerRejected = 4;
    static constexpr int32_t kStopIdentityMismatch = 6;
    static constexpr int32_t kStopIdentityGuardsFailed = 7;
    static constexpr int32_t kStopReconnectBudgetExhausted = 8;
    static constexpr int32_t kStopOwnershipRejected = 9;

    explicit ConnectionLifetimeStateMachine(bool allow_park = false) noexcept
        : allow_park_(allow_park) {}

    void on_disconnected(std::optional<uint32_t> eresult) noexcept;
    void park() noexcept;
    void sample(int64_t elapsed_ms, bool logged_on, bool identity_matches, bool identity_guards) noexcept;
    bool request_activation(int64_t elapsed_ms) noexcept;

    bool authenticated() const noexcept { return authenticated_; }
    bool parked() const noexcept { return parked_; }
    bool reconnecting() const noexcept { return !authenticated_ && stop_reason_code_ == kStopNone; }
    int32_t stop_reason_code() const noexcept { return stop_reason_code_; }
    std::optional<uint32_t> disconnect_result() const noexcept { return disconnect_result_; }

private:
    bool allow_park_{false};
    bool authenticated_{true};
    bool parked_{false};
    int32_t stop_reason_code_{kStopNone};
    std::optional<int64_t> disconnected_at_ms_;
    std::optional<uint32_t> disconnect_result_;
};

// Exclusive non-blocking OS file lease preventing concurrent host instances on
// the same profile/prefix state directory.
class RS_API ServiceLeaseLock final {
public:
    ServiceLeaseLock() = default;
    ~ServiceLeaseLock();

    ServiceLeaseLock(const ServiceLeaseLock&) = delete;
    ServiceLeaseLock& operator=(const ServiceLeaseLock&) = delete;
    ServiceLeaseLock(ServiceLeaseLock&& other) noexcept;
    ServiceLeaseLock& operator=(ServiceLeaseLock&& other) noexcept;

    bool acquire_path(std::string_view lease_file_path) noexcept;
#if !defined(_WIN32)
    bool adopt_and_lock_fd(int fd) noexcept;
#endif
    void release() noexcept;

    bool is_held() const noexcept { return held_; }
    const std::string& path() const noexcept { return path_; }

private:
    std::string path_;
    bool held_{false};
    bool owns_descriptor_{false};
#if !defined(_WIN32)
    int fd_{-1};
#else
    void* handle_{nullptr};
#endif
};

} // namespace readysteam::game_integration
