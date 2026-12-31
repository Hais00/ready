// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <ReadySteam/ReadySteamVersion.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>

namespace readysteam::game_integration {

enum class ResidentCommand : int32_t {
    None = 0,
    Reconnect = 1, // "RDYR"
    Park = 2,      // "RDYP"
};

struct RS_API ResidentControlFrame {
    ResidentCommand command{ResidentCommand::None};
    uint64_t steam_id{0};
    uint64_t epoch{0};
    bool has_epoch{false};
};

struct RS_API ResidentControlConfig {
    uint64_t expected_steam_id{0};
    uint64_t initial_epoch{1};
    bool require_epoch_trailer{false};
    bool require_same_uid{true};
    uint32_t io_timeout_ms{5000};
};

enum class ResidentClientStatus : int32_t {
    Accepted = 0,
    Rejected = 1,
    InvalidConfig = 2,
    Timeout = 3,
    IoError = 4,
};

// Wire protocol & endpoint naming for ReadyResident-* control channel:
//   12-byte frame (Wine/Windows NativeResidentControl parity):
//     [0..3]  "RDYR" (reconnect) or "RDYP" (park)
//     [4..11] expected_steam_id (u64be)
//   20-byte epoch-fenced frame (when require_epoch_trailer == true):
//     [0..3]   "RDYR" or "RDYP"
//     [4..11]  expected_steam_id (u64be)
//     [12..19] session_epoch (u64be, >= 1)
//   Response: 1 byte (0x01 = accepted, 0x00 = rejected).
class RS_API ResidentControlCodec final {
public:
    static constexpr size_t kFrameBytes = 12;
    static constexpr size_t kEpochFrameBytes = 20;
    static constexpr uint32_t kDefaultServerTimeoutMs = 5000;
    static constexpr uint32_t kDefaultClientTimeoutMs = 8000;

    static bool is_valid_hex_uuid32(std::string_view text) noexcept;
    static bool is_valid_ipc_namespace(std::string_view ipc_namespace) noexcept;

    // Validates ReadyResident-<ReadyNative-<32hex>>-<32hex> naming inputs.
    static bool build_endpoint_name(
        std::string_view ipc_namespace,
        std::string_view prefix_nonce,
        std::string& out_name);

    static bool build_platform_endpoint(
        std::string_view ipc_namespace,
        std::string_view prefix_nonce,
        std::string_view posix_runtime_dir,
        std::string& out_endpoint);

    static bool encode_control_frame(
        ResidentCommand command,
        uint64_t steam_id,
        std::array<uint8_t, kFrameBytes>& out_frame) noexcept;

    static bool decode_control_frame(
        std::span<const uint8_t> bytes,
        uint64_t expected_steam_id,
        ResidentControlFrame& out_frame) noexcept;

    static bool encode_epoch_frame(
        ResidentCommand command,
        uint64_t steam_id,
        uint64_t session_epoch,
        std::array<uint8_t, kEpochFrameBytes>& out_frame) noexcept;

    static bool decode_epoch_frame(
        std::span<const uint8_t> bytes,
        uint64_t expected_steam_id,
        uint64_t expected_epoch,
        ResidentControlFrame& out_frame) noexcept;
};

class RS_API ResidentControlServer final {
public:
    using CommandCallback = std::function<void(ResidentCommand command, uint64_t epoch)>;

    ResidentControlServer() = default;
    ~ResidentControlServer();

    ResidentControlServer(const ResidentControlServer&) = delete;
    ResidentControlServer& operator=(const ResidentControlServer&) = delete;

    bool start(
        std::string endpoint_path,
        const ResidentControlConfig& config,
        CommandCallback on_command = {});

    void stop() noexcept;

    void set_epoch(uint64_t next_epoch) noexcept;
    uint64_t current_epoch() const noexcept { return current_epoch_.load(std::memory_order_acquire); }

    bool take_request() noexcept;
    ResidentCommand take_command(uint64_t expected_epoch = 0) noexcept;

    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
    const std::string& endpoint_path() const noexcept { return endpoint_path_; }
    uint64_t accepted_count() const noexcept { return accepted_count_.load(std::memory_order_acquire); }
    uint64_t rejected_count() const noexcept { return rejected_count_.load(std::memory_order_acquire); }

private:
    void accept_loop();
    void handle_raw_request(std::span<const uint8_t> bytes, bool& out_accepted);

    std::string endpoint_path_;
    ResidentControlConfig config_{};
    CommandCallback on_command_;

    std::atomic<uint64_t> current_epoch_{1};
    std::atomic<int32_t> pending_command_{0};
    std::atomic<uint64_t> pending_epoch_{0};
    std::atomic<uint64_t> accepted_count_{0};
    std::atomic<uint64_t> rejected_count_{0};

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::mutex cmd_mutex_;
    std::thread worker_;

#if !defined(_WIN32)
    int listen_fd_{-1};
    int wake_pipe_[2]{-1, -1};
#else
    void* listen_pipe_{nullptr};
#endif
};

class RS_API ResidentControlClient final {
public:
    static ResidentClientStatus send_command(
        std::string_view endpoint_path,
        ResidentCommand command,
        uint64_t steam_id,
        uint32_t timeout_ms = ResidentControlCodec::kDefaultClientTimeoutMs,
        std::optional<uint64_t> session_epoch = std::nullopt) noexcept;
};

} // namespace readysteam::game_integration
