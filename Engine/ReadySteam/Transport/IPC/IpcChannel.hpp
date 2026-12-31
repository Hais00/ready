// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "IpcProtocol.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <thread>

namespace readysteam::transport::ipc {

class IpcTransport {
public:
    virtual ~IpcTransport() = default;

    // Reads exactly dst.size() bytes unless stop_flag becomes true, EOF occurs, or I/O fails.
    virtual bool read_exact(
        std::span<uint8_t> dst,
        const std::atomic<bool>& stop_flag,
        bool& out_eof) = 0;

    // Writes all bytes in src atomically/completely.
    virtual bool write_all(std::span<const uint8_t> src) = 0;

    // Unblocks any in-progress read_exact without closing the underlying handle yet.
    virtual void request_stop() noexcept = 0;

    // Closes underlying transport handles.
    virtual void close() noexcept = 0;

    virtual bool is_open() const noexcept = 0;
};

#if !defined(_WIN32)
class PosixFdTransport final : public IpcTransport {
public:
    explicit PosixFdTransport(int fd, bool take_ownership = true) noexcept;
    PosixFdTransport(int read_fd, int write_fd, bool take_ownership = true) noexcept;
    ~PosixFdTransport() override;

    PosixFdTransport(const PosixFdTransport&) = delete;
    PosixFdTransport& operator=(const PosixFdTransport&) = delete;

    bool read_exact(
        std::span<uint8_t> dst,
        const std::atomic<bool>& stop_flag,
        bool& out_eof) override;

    bool write_all(std::span<const uint8_t> src) override;
    void request_stop() noexcept override;
    void close() noexcept override;
    bool is_open() const noexcept override;

    int read_fd() const noexcept { return read_fd_; }
    int write_fd() const noexcept { return write_fd_; }

private:
    void init_wake_pipe() noexcept;

    int read_fd_{-1};
    int write_fd_{-1};
    bool owns_fds_{true};
    int wake_pipe_[2]{-1, -1};
    std::atomic<bool> open_{false};
    std::atomic<bool> stop_requested_{false};
    std::mutex close_mutex_;
};
#else
class WindowsPipeTransport final : public IpcTransport {
public:
    using Handle = void*;
    WindowsPipeTransport(Handle read_handle, Handle write_handle, bool take_ownership = true) noexcept;
    ~WindowsPipeTransport() override;

    WindowsPipeTransport(const WindowsPipeTransport&) = delete;
    WindowsPipeTransport& operator=(const WindowsPipeTransport&) = delete;

    bool read_exact(
        std::span<uint8_t> dst,
        const std::atomic<bool>& stop_flag,
        bool& out_eof) override;

    bool write_all(std::span<const uint8_t> src) override;
    void request_stop() noexcept override;
    void close() noexcept override;
    bool is_open() const noexcept override;

private:
    Handle read_handle_{nullptr};
    Handle write_handle_{nullptr};
    bool owns_handles_{true};
    std::atomic<bool> open_{false};
    std::atomic<bool> stop_requested_{false};
    std::mutex close_mutex_;
};
#endif

struct IpcChannelConfig {
    std::array<uint8_t, kIpcSecretBytes> session_secret{};
    std::array<uint8_t, 16> expected_profile_uuid{};
    bool enforce_profile_uuid{true};
    uint64_t min_session_epoch{0};
    bool close_on_policy_violation{false};
};

class IpcChannel final {
public:
    using OnFrame = std::function<void(IpcFrame&&)>;
    using OnClosed = std::function<void(rs_error_t reason)>;
    using OnPolicyViolation = std::function<void(
        const IpcFrameHeader& header,
        rs_error_t reason,
        std::string_view detail)>;

    IpcChannel(std::shared_ptr<IpcTransport> transport, IpcChannelConfig config);
    ~IpcChannel();

    IpcChannel(const IpcChannel&) = delete;
    IpcChannel& operator=(const IpcChannel&) = delete;

    bool start(
        OnFrame on_frame,
        OnClosed on_closed,
        OnPolicyViolation on_violation = {});

    bool send_frame(const IpcFrameHeader& header, std::span<const uint8_t> payload);

    void close() noexcept;

    void update_min_session_epoch(uint64_t min_epoch) noexcept;
    uint64_t min_session_epoch() const noexcept;
    bool is_open() const noexcept;

    uint64_t rejected_uuid_count() const noexcept;
    uint64_t rejected_epoch_count() const noexcept;
    uint64_t protocol_error_count() const noexcept;

private:
    struct State {
        std::shared_ptr<IpcTransport> transport;
        IpcChannelConfig config;
        std::atomic<uint64_t> min_session_epoch{0};

        std::mutex write_mutex;
        std::atomic<bool> started{false};
        std::atomic<bool> stop_flag{false};
        std::atomic<bool> local_close{false};
        std::atomic<bool> closed_notified{false};

        std::atomic<uint64_t> rejected_uuid_count{0};
        std::atomic<uint64_t> rejected_epoch_count{0};
        std::atomic<uint64_t> protocol_error_count{0};

        OnFrame on_frame;
        OnClosed on_closed;
        OnPolicyViolation on_violation;
    };

    static void reader_loop(const std::shared_ptr<State>& state);
    static void notify_closed(const std::shared_ptr<State>& state, rs_error_t reason) noexcept;

    std::shared_ptr<State> state_;
    std::mutex thread_mutex_;
    std::thread reader_thread_;
};

} // namespace readysteam::transport::ipc
