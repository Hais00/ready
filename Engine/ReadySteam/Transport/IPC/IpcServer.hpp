// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "IpcChannel.hpp"
#include "IpcProtocol.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace readysteam::transport::ipc {

struct IpcServerConfig {
    std::array<uint8_t, kIpcSecretBytes> session_secret{};
    std::array<uint8_t, 16> profile_uuid{};
    uint64_t initial_session_epoch{1};
    bool enforce_profile_uuid{true};
    bool require_same_uid{true};
};

class IpcRequestContext final {
public:
    using ReplyFn = std::function<bool(
        uint32_t msg_type,
        uint16_t flags,
        std::span<const uint8_t> payload)>;

    IpcRequestContext(
        uint64_t request_id,
        uint32_t msg_type,
        uint64_t session_epoch,
        std::array<uint8_t, 16> profile_uuid,
        std::vector<uint8_t> payload,
        ReplyFn reply_fn);
    ~IpcRequestContext();

    uint64_t request_id() const noexcept { return request_id_; }
    uint32_t msg_type() const noexcept { return msg_type_; }
    uint64_t session_epoch() const noexcept { return session_epoch_; }
    const std::array<uint8_t, 16>& profile_uuid() const noexcept { return profile_uuid_; }
    const std::vector<uint8_t>& payload() const noexcept { return payload_; }

    bool is_cancelled() const noexcept { return cancelled_.load(std::memory_order_acquire); }
    bool is_replied() const noexcept { return replied_.load(std::memory_order_acquire); }

    void clear_payload() noexcept;
    void set_cancel_handler(std::function<void()> on_cancel);
    void mark_cancelled() noexcept;

    bool reply(std::span<const uint8_t> response_payload = {}, uint32_t reply_msg_type = 0);
    bool reply_part(std::span<const uint8_t> response_payload);
    bool reply_error(
        rs_error_t error,
        uint32_t steam_eresult = 0,
        rs_failure_reason_t reason = RS_FAIL_REASON_NONE,
        uint32_t retry_after_sec = 0,
        std::string_view detail_code = {});

private:
    uint64_t request_id_{0};
    uint32_t msg_type_{0};
    uint64_t session_epoch_{0};
    std::array<uint8_t, 16> profile_uuid_{};
    std::vector<uint8_t> payload_;
    ReplyFn reply_fn_;

    std::atomic<bool> cancelled_{false};
    std::atomic<bool> replied_{false};
    std::mutex reply_mutex_;
    std::mutex cancel_mutex_;
    std::function<void()> on_cancel_;
};

class IpcServer final {
public:
    using RequestHandler = std::function<void(std::shared_ptr<IpcRequestContext>)>;

    explicit IpcServer(IpcServerConfig config);
    ~IpcServer();

    IpcServer(const IpcServer&) = delete;
    IpcServer& operator=(const IpcServer&) = delete;

    void set_request_handler(RequestHandler handler);

    // Starts accepting connections on a UDS socket path (POSIX) or NamedPipe (Windows).
    bool start_listen(const std::string& endpoint_path);

    // Attaches a pre-connected transport (e.g. socketpair or anonymous pipe).
    bool attach_transport(std::shared_ptr<IpcTransport> transport);

    // Broadcasts an unsolicited event to all connected clients.
    size_t send_event(uint32_t msg_type, std::span<const uint8_t> payload = {}, uint64_t event_epoch = 0);

    // Monotonically updates the server's session epoch (rejects requests with older epochs).
    void update_session_epoch(uint64_t next_epoch) noexcept;
    uint64_t current_session_epoch() const noexcept;

    size_t client_count() const;
    uint64_t rejected_uuid_count() const noexcept;
    uint64_t rejected_epoch_count() const noexcept;
    uint64_t protocol_error_count() const noexcept;

    void stop() noexcept;

private:
    struct ClientConnection : public std::enable_shared_from_this<ClientConnection> {
        uint64_t id{0};
        std::shared_ptr<IpcChannel> channel;
        std::mutex requests_mutex;
        std::unordered_map<uint64_t, std::shared_ptr<IpcRequestContext>> active_requests;
    };

    void accept_loop();
    void handle_frame(const std::shared_ptr<ClientConnection>& conn, IpcFrame&& frame);
    void handle_client_closed(uint64_t conn_id, rs_error_t reason);
    void send_error_reply(
        const std::shared_ptr<ClientConnection>& conn,
        uint64_t request_id,
        uint32_t msg_type,
        rs_error_t error,
        std::string_view detail_code);

    IpcServerConfig config_;
    std::shared_ptr<std::atomic<uint64_t>> session_epoch_;
    std::atomic<uint64_t> next_conn_id_{1};
    std::atomic<bool> stopping_{false};

    std::mutex handler_mutex_;
    RequestHandler request_handler_;

    mutable std::mutex clients_mutex_;
    std::unordered_map<uint64_t, std::shared_ptr<ClientConnection>> clients_;

    std::atomic<uint64_t> rejected_uuid_count_{0};
    std::atomic<uint64_t> rejected_epoch_count_{0};
    std::atomic<uint64_t> protocol_error_count_{0};

    std::mutex listen_mutex_;
    std::thread accept_thread_;
    std::string endpoint_path_;
#if !defined(_WIN32)
    int listen_fd_{-1};
    int accept_wake_pipe_[2]{-1, -1};
#else
    std::atomic<bool> pipe_listening_{false};
#endif
};

} // namespace readysteam::transport::ipc
