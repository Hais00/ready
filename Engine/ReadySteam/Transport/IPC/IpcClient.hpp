// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "IpcChannel.hpp"
#include "IpcProtocol.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace readysteam::transport::ipc {

struct IpcClientConfig {
    std::array<uint8_t, kIpcSecretBytes> session_secret{};
    std::array<uint8_t, 16> profile_uuid{};
    uint64_t session_epoch{1};
    std::chrono::milliseconds default_timeout{std::chrono::seconds(30)};
    bool enforce_profile_uuid{true};
    bool require_same_uid{true};
};

class IpcClient final {
public:
    using ResponseCallback = std::function<void(
        const rs_result_info_t& status,
        std::vector<uint8_t>&& payload)>;

    using StreamCallback = std::function<void(
        const rs_result_info_t& status, std::vector<uint8_t>&& payload, bool final)>;

    using EventCallback = std::function<void(
        uint32_t msg_type,
        uint64_t session_epoch,
        std::span<const uint8_t> payload)>;

    using DisconnectCallback = std::function<void(rs_error_t reason)>;

    explicit IpcClient(IpcClientConfig config);
    ~IpcClient();

    IpcClient(const IpcClient&) = delete;
    IpcClient& operator=(const IpcClient&) = delete;

    void set_event_callback(EventCallback cb);
    void set_disconnect_callback(DisconnectCallback cb);

    // Connects to a UDS socket path (POSIX) or NamedPipe (Windows).
    bool connect_endpoint(const std::string& endpoint_path);

    // Attaches a pre-connected transport (e.g. socketpair or anonymous pipe).
    bool attach_transport(std::shared_ptr<IpcTransport> transport);

    // Sends an async request and returns request_id (> 0), or 0 on send failure.
    uint64_t send_request(
        uint32_t msg_type,
        std::span<const uint8_t> payload,
        ResponseCallback callback,
        std::chrono::milliseconds timeout = std::chrono::milliseconds::zero());

    uint64_t send_streaming_request(
        uint32_t msg_type, std::span<const uint8_t> payload, StreamCallback callback,
        std::chrono::milliseconds timeout = std::chrono::milliseconds::zero());

    // Sends MSG_CANCEL carrying target_request_id and resolves local pending callback
    // with RS_ERR_CANCELLED.
    rs_error_t cancel_request(uint64_t request_id);

    // Monotonically updates client session epoch & channel min_session_epoch fencing.
    void update_session_epoch(uint64_t next_epoch) noexcept;
    uint64_t session_epoch() const noexcept;

    bool is_connected() const noexcept;
    size_t pending_count() const;

    uint64_t rejected_uuid_count() const noexcept;
    uint64_t rejected_epoch_count() const noexcept;
    uint64_t protocol_error_count() const noexcept;

    void close() noexcept;

private:
    struct Delivery {
        explicit Delivery(StreamCallback fn) : callback(std::move(fn)) {}
        std::recursive_mutex mutex;
        StreamCallback callback;
        bool terminal{false};
    };

    struct PendingRequest {
        uint32_t type{0};
        std::chrono::steady_clock::time_point deadline;
        std::shared_ptr<Delivery> delivery;
        bool streaming{false};
    };

    uint64_t start_request(uint32_t type, std::span<const uint8_t> payload, StreamCallback callback,
                           bool streaming, std::chrono::milliseconds timeout);
    void cancel_remote(uint64_t request_id);
    static void deliver(const std::shared_ptr<Delivery>& target, const rs_result_info_t& result,
                        std::vector<uint8_t> payload, bool final = true);

    void handle_frame(IpcFrame&& frame);
    void handle_channel_closed(rs_error_t reason);
    void timeout_loop();
    void drain_pending(rs_error_t error, std::string_view detail_code);

    IpcClientConfig config_;
    std::atomic<uint64_t> session_epoch_{1};
    std::atomic<uint64_t> next_request_id_{1};
    std::atomic<bool> connected_{false};
    std::atomic<bool> stop_timeout_{false};
    std::atomic<bool> local_close_{false};

    mutable std::mutex channel_mutex_;
    std::shared_ptr<IpcChannel> channel_;

    std::mutex callback_mutex_;
    EventCallback on_event_;
    DisconnectCallback on_disconnect_;

    mutable std::mutex pending_mutex_;
    std::condition_variable timeout_cv_;
    std::unordered_map<uint64_t, PendingRequest> pending_;
    std::thread timeout_thread_;
};

} // namespace readysteam::transport::ipc
