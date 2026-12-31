// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <ReadySteam/ReadySteamVersion.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string_view>
#include <thread>

namespace readysteam::game_integration {

enum class LifelineCommandKind : int32_t {
    ActivateApp = 1,
    SetPersona = 2,
};

struct RS_API LifelineCommand {
    LifelineCommandKind kind{LifelineCommandKind::ActivateApp};
    uint32_t app_id{0};
    uint32_t request_id{0};
    uint32_t persona_state{0};
};

struct RS_API LifelineConfig {
    bool require_pipe{true};
    bool require_read_only{true};
    bool allow_resident_commands{false};
    bool take_ownership{true};
    uint32_t poll_interval_ms{50};
    uint32_t startup_timeout_ms{0};
};

struct RS_API LifelineCallbacks {
    std::function<void(int reason_code)> on_teardown;
    std::function<void(uint32_t app_id, uint32_t request_id)> on_activate_app;
    std::function<void(uint32_t persona_state)> on_persona_state;
};

// Monitors the parent-owned lifeline pipe (RDYA/RDYP commands and EOF) and
// drives clean session teardown when the parent exits or closes the writer.
class RS_API LifelineMonitor final {
public:
    static constexpr int kReasonProtocolError = 41;
    static constexpr int kReasonParentEof = 42;
    static constexpr int kReasonSignal = 44;
    static constexpr int kReasonStartupTimeout = 70;
    static constexpr int kReasonStopped = 0;

    static constexpr size_t kCommandFrameBytes = 12;

    LifelineMonitor() = default;
    ~LifelineMonitor();

    LifelineMonitor(const LifelineMonitor&) = delete;
    LifelineMonitor& operator=(const LifelineMonitor&) = delete;

    static bool encode_rdya_frame(
        uint32_t app_id,
        uint32_t request_id,
        std::array<uint8_t, kCommandFrameBytes>& out_frame) noexcept;

    static bool encode_rdyp_frame(
        uint32_t persona_state,
        std::array<uint8_t, kCommandFrameBytes>& out_frame) noexcept;

    static bool decode_command_frame(
        std::span<const uint8_t> bytes,
        LifelineCommand& out_command) noexcept;

#if !defined(_WIN32)
    static bool resolve_env_fd(int& out_fd) noexcept;

    bool start_from_fd(
        int fd,
        const LifelineConfig& config = {},
        LifelineCallbacks callbacks = {});
#else
    static bool resolve_env_handle(void*& out_handle) noexcept;
    static bool capture_wine_stderr_handle(void*& out_handle) noexcept;

    bool start_from_native_handle(
        void* handle,
        const LifelineConfig& config = {},
        LifelineCallbacks callbacks = {});
#endif

    bool start_from_env(
        const LifelineConfig& config = {},
        LifelineCallbacks callbacks = {});

    void mark_active() noexcept;
    bool wait_for_eof(uint32_t timeout_ms) noexcept;
    void stop() noexcept;

    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
    bool eof_observed() const noexcept { return eof_observed_.load(std::memory_order_acquire); }
    int stop_reason() const noexcept { return stop_reason_.load(std::memory_order_acquire); }

private:
    void monitor_loop();
    void trigger_teardown(int reason_code, bool from_eof);

    LifelineConfig config_{};
    LifelineCallbacks callbacks_{};

#if !defined(_WIN32)
    int lifeline_fd_{-1};
    int wake_pipe_[2]{-1, -1};
    int saved_flags_{-1};
    bool restore_flags_{false};
#else
    void* lifeline_handle_{nullptr};
#endif

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> eof_observed_{false};
    std::atomic<bool> active_{false};
    std::atomic<int> stop_reason_{0};

    std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;
};

} // namespace readysteam::game_integration
