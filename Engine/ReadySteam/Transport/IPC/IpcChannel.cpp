// SPDX-License-Identifier: GPL-3.0-only
#include "IpcChannel.hpp"

#include "Core/Crypto.hpp"

#include <openssl/crypto.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <vector>

#if !defined(_WIN32)
#  include <fcntl.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
#else
#  include "Windows/WindowsPipe.hpp"
#endif

namespace readysteam::transport::ipc {

namespace {
struct CleanseBuffer {
    std::vector<uint8_t>& bytes;
    ~CleanseBuffer() { if (!bytes.empty()) OPENSSL_cleanse(bytes.data(), bytes.size()); }
};
} // namespace


#if !defined(_WIN32)
namespace {

void set_fd_cloexec(int fd) noexcept {
    if (fd < 0) {
        return;
    }
    const int flags = ::fcntl(fd, F_GETFD);
    if (flags >= 0) {
        ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

void set_fd_nonblock(int fd) noexcept {
    if (fd < 0) {
        return;
    }
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags >= 0) {
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

void set_fd_nosigpipe(int fd) noexcept {
    if (fd < 0) {
        return;
    }
#if defined(SO_NOSIGPIPE)
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
#if defined(F_SETNOSIGPIPE)
    ::fcntl(fd, F_SETNOSIGPIPE, 1);
#endif
#if !defined(SO_NOSIGPIPE) && !defined(F_SETNOSIGPIPE)
    (void)fd;
#endif
}

} // namespace

PosixFdTransport::PosixFdTransport(int fd, bool take_ownership) noexcept
    : read_fd_(fd),
      write_fd_(fd),
      owns_fds_(take_ownership),
      open_(fd >= 0) {
    set_fd_cloexec(fd);
    set_fd_nosigpipe(fd);
    init_wake_pipe();
}

PosixFdTransport::PosixFdTransport(int read_fd, int write_fd, bool take_ownership) noexcept
    : read_fd_(read_fd),
      write_fd_(write_fd),
      owns_fds_(take_ownership),
      open_(read_fd >= 0 && write_fd >= 0) {
    set_fd_cloexec(read_fd);
    set_fd_cloexec(write_fd);
    set_fd_nosigpipe(read_fd);
    set_fd_nosigpipe(write_fd);
    init_wake_pipe();
}

PosixFdTransport::~PosixFdTransport() {
    close();
}

void PosixFdTransport::init_wake_pipe() noexcept {
    if (::pipe(wake_pipe_) == 0) {
        set_fd_cloexec(wake_pipe_[0]);
        set_fd_cloexec(wake_pipe_[1]);
        set_fd_nonblock(wake_pipe_[0]);
        set_fd_nonblock(wake_pipe_[1]);
    } else {
        wake_pipe_[0] = -1;
        wake_pipe_[1] = -1;
    }
}

bool PosixFdTransport::read_exact(
    std::span<uint8_t> dst,
    const std::atomic<bool>& stop_flag,
    bool& out_eof) {
    out_eof = false;
    if (dst.empty()) {
        return true;
    }
    if (!open_.load(std::memory_order_acquire) || read_fd_ < 0) {
        return false;
    }

    size_t offset = 0;
    while (offset < dst.size()) {
        if (stop_flag.load(std::memory_order_acquire) ||
            stop_requested_.load(std::memory_order_acquire)) {
            return false;
        }

        struct pollfd pfds[2]{};
        pfds[0].fd = read_fd_;
        pfds[0].events = POLLIN;
        nfds_t nfds = 1;
        if (wake_pipe_[0] >= 0) {
            pfds[1].fd = wake_pipe_[0];
            pfds[1].events = POLLIN;
            nfds = 2;
        }

        const int pr = ::poll(pfds, nfds, -1);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }

        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) != 0) {
            uint8_t drain[16];
            while (::read(wake_pipe_[0], drain, sizeof(drain)) > 0) {
            }
            return false;
        }

        if (stop_flag.load(std::memory_order_acquire) ||
            stop_requested_.load(std::memory_order_acquire)) {
            return false;
        }

        if ((pfds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
            if ((pfds[0].revents & POLLNVAL) != 0) {
                return false;
            }
            const ssize_t n = ::read(
                read_fd_,
                dst.data() + offset,
                dst.size() - offset);
            if (n > 0) {
                offset += static_cast<size_t>(n);
                continue;
            }
            if (n == 0) {
                out_eof = true;
                return false;
            }
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            if (errno == ECONNRESET || errno == EPIPE) {
                out_eof = true;
            }
            return false;
        }
    }
    return true;
}

bool PosixFdTransport::write_all(std::span<const uint8_t> src) {
    if (src.empty()) {
        return true;
    }
    if (!open_.load(std::memory_order_acquire) || write_fd_ < 0 ||
        stop_requested_.load(std::memory_order_acquire)) {
        return false;
    }

    size_t offset = 0;
    while (offset < src.size()) {
        if (stop_requested_.load(std::memory_order_acquire)) {
            return false;
        }
#if defined(MSG_NOSIGNAL)
        ssize_t n = ::send(write_fd_, src.data() + offset, src.size() - offset, MSG_NOSIGNAL);
        if (n < 0 && errno == ENOTSOCK) {
            n = ::write(write_fd_, src.data() + offset, src.size() - offset);
        }
#else
        const ssize_t n = ::write(write_fd_, src.data() + offset, src.size() - offset);
#endif
        if (n > 0) {
            offset += static_cast<size_t>(n);
            continue;
        }
        if (n == 0) {
            return false;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            struct pollfd pfd{};
            pfd.fd = write_fd_;
            pfd.events = POLLOUT;
            const int pr = ::poll(&pfd, 1, 1000);
            if (pr < 0 && errno == EINTR) {
                continue;
            }
            if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

void PosixFdTransport::request_stop() noexcept {
    std::lock_guard<std::mutex> lock(close_mutex_);
    stop_requested_.store(true, std::memory_order_release);
    if (wake_pipe_[1] >= 0 && wake_pipe_[0] >= 0) {
        const uint8_t b = 1;
        const ssize_t ignored = ::write(wake_pipe_[1], &b, 1);
        (void)ignored;
    }
    if (read_fd_ >= 0) {
        ::shutdown(read_fd_, SHUT_RDWR);
    }
    if (write_fd_ >= 0 && write_fd_ != read_fd_) {
        ::shutdown(write_fd_, SHUT_RDWR);
    }
}

void PosixFdTransport::close() noexcept {
    std::lock_guard<std::mutex> lock(close_mutex_);
    stop_requested_.store(true, std::memory_order_release);
    open_.store(false, std::memory_order_release);

    // Close write end before read end so concurrent wake writes can never hit SIGPIPE.
    if (wake_pipe_[1] >= 0) {
        ::close(wake_pipe_[1]);
        wake_pipe_[1] = -1;
    }
    if (wake_pipe_[0] >= 0) {
        ::close(wake_pipe_[0]);
        wake_pipe_[0] = -1;
    }

    if (owns_fds_) {
        if (read_fd_ >= 0) {
            ::close(read_fd_);
        }
        if (write_fd_ >= 0 && write_fd_ != read_fd_) {
            ::close(write_fd_);
        }
    }
    read_fd_ = -1;
    write_fd_ = -1;
}

bool PosixFdTransport::is_open() const noexcept {
    return open_.load(std::memory_order_acquire) &&
           !stop_requested_.load(std::memory_order_acquire);
}

#else // _WIN32

WindowsPipeTransport::WindowsPipeTransport(
    Handle read_handle,
    Handle write_handle,
    bool take_ownership) noexcept
    : read_handle_(read_handle),
      write_handle_(write_handle),
      owns_handles_(take_ownership),
      open_(read_handle != nullptr &&
            read_handle != platform::windows::WindowsPipe::kInvalidHandle &&
            write_handle != nullptr &&
            write_handle != platform::windows::WindowsPipe::kInvalidHandle) {}

WindowsPipeTransport::~WindowsPipeTransport() {
    close();
}

bool WindowsPipeTransport::read_exact(
    std::span<uint8_t> dst,
    const std::atomic<bool>& stop_flag,
    bool& out_eof) {
    out_eof = false;
    if (dst.empty()) {
        return true;
    }
    if (!open_.load(std::memory_order_acquire)) {
        return false;
    }

    size_t offset = 0;
    while (offset < dst.size()) {
        if (stop_flag.load(std::memory_order_acquire) ||
            stop_requested_.load(std::memory_order_acquire)) {
            return false;
        }
        size_t chunk_read = 0;
        bool eof = false;
        bool timed_out = false;
        const bool ok = platform::windows::WindowsPipe::read_bounded(
            read_handle_,
            dst.subspan(offset),
            chunk_read,
            std::chrono::milliseconds(200),
            eof,
            timed_out);
        if (ok) {
            offset += chunk_read;
            continue;
        }
        if (timed_out) {
            continue;
        }
        out_eof = eof;
        return false;
    }
    return true;
}

bool WindowsPipeTransport::write_all(std::span<const uint8_t> src) {
    if (!open_.load(std::memory_order_acquire) ||
        stop_requested_.load(std::memory_order_acquire)) {
        return false;
    }
    return platform::windows::WindowsPipe::write_all_bounded(
        write_handle_,
        src,
        std::chrono::milliseconds(5000));
}

void WindowsPipeTransport::request_stop() noexcept {
    stop_requested_.store(true, std::memory_order_release);
}

void WindowsPipeTransport::close() noexcept {
    std::lock_guard<std::mutex> lock(close_mutex_);
    stop_requested_.store(true, std::memory_order_release);
    open_.store(false, std::memory_order_release);
    if (owns_handles_) {
        if (read_handle_ == write_handle_) {
            platform::windows::WindowsPipe::close_handle(read_handle_);
            write_handle_ = platform::windows::WindowsPipe::kInvalidHandle;
        } else {
            platform::windows::WindowsPipe::close_handle(read_handle_);
            platform::windows::WindowsPipe::close_handle(write_handle_);
        }
    }
}

bool WindowsPipeTransport::is_open() const noexcept {
    return open_.load(std::memory_order_acquire) &&
           !stop_requested_.load(std::memory_order_acquire);
}
#endif

IpcChannel::IpcChannel(std::shared_ptr<IpcTransport> transport, IpcChannelConfig config)
    : state_(std::make_shared<State>()) {
    state_->transport = std::move(transport);
    state_->config = config;
    state_->min_session_epoch.store(config.min_session_epoch, std::memory_order_release);
}

IpcChannel::~IpcChannel() {
    close();
}

bool IpcChannel::start(
    OnFrame on_frame,
    OnClosed on_closed,
    OnPolicyViolation on_violation) {
    std::lock_guard<std::mutex> lock(thread_mutex_);
    if (!state_ || !state_->transport || !state_->transport->is_open()) {
        return false;
    }
    if (state_->started.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }

    state_->on_frame = std::move(on_frame);
    state_->on_closed = std::move(on_closed);
    state_->on_violation = std::move(on_violation);

    auto st = state_;
    reader_thread_ = std::thread([st]() {
        reader_loop(st);
    });
    return true;
}

bool IpcChannel::send_frame(const IpcFrameHeader& header, std::span<const uint8_t> payload) {
    auto st = state_;
    if (!st || !st->transport || st->stop_flag.load(std::memory_order_acquire) ||
        !st->transport->is_open()) {
        return false;
    }

    std::vector<uint8_t> wire;
    const CleanseBuffer clear_wire{wire};
    if (!IpcProtocol::encode_frame(header, payload, st->config.session_secret, wire)) {
        return false;
    }

    bool ok = false;
    {
        std::lock_guard<std::mutex> wlock(st->write_mutex);
        if (!st->stop_flag.load(std::memory_order_acquire) && st->transport->is_open()) {
            ok = st->transport->write_all(wire);
        }
    }

    if (!ok) {
        st->stop_flag.store(true, std::memory_order_release);
        st->transport->request_stop();
    }
    return ok;
}

void IpcChannel::close() noexcept {
    auto st = state_;
    if (!st) {
        return;
    }

    st->local_close.store(true, std::memory_order_release);
    st->stop_flag.store(true, std::memory_order_release);
    if (st->transport) {
        st->transport->request_stop();
    }

    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(thread_mutex_);
        if (reader_thread_.joinable()) {
            if (reader_thread_.get_id() == std::this_thread::get_id()) {
                reader_thread_.detach();
            } else {
                to_join = std::move(reader_thread_);
            }
        }
    }

    if (to_join.joinable()) {
        to_join.join();
    }

    if (st->transport) {
        std::lock_guard<std::mutex> wlock(st->write_mutex);
        st->transport->close();
    }
    notify_closed(st, RS_ERR_CANCELLED);
}

void IpcChannel::update_min_session_epoch(uint64_t min_epoch) noexcept {
    if (!state_) {
        return;
    }
    uint64_t cur = state_->min_session_epoch.load(std::memory_order_acquire);
    while (min_epoch > cur &&
           !state_->min_session_epoch.compare_exchange_weak(
               cur, min_epoch, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
}

uint64_t IpcChannel::min_session_epoch() const noexcept {
    return state_ ? state_->min_session_epoch.load(std::memory_order_acquire) : 0;
}

bool IpcChannel::is_open() const noexcept {
    return state_ && state_->transport && state_->transport->is_open() &&
           !state_->stop_flag.load(std::memory_order_acquire);
}

uint64_t IpcChannel::rejected_uuid_count() const noexcept {
    return state_ ? state_->rejected_uuid_count.load(std::memory_order_acquire) : 0;
}

uint64_t IpcChannel::rejected_epoch_count() const noexcept {
    return state_ ? state_->rejected_epoch_count.load(std::memory_order_acquire) : 0;
}

uint64_t IpcChannel::protocol_error_count() const noexcept {
    return state_ ? state_->protocol_error_count.load(std::memory_order_acquire) : 0;
}

void IpcChannel::notify_closed(const std::shared_ptr<State>& state, rs_error_t reason) noexcept {
    if (!state) {
        return;
    }
    if (state->closed_notified.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (state->on_closed) {
        try {
            state->on_closed(reason);
        } catch (...) {
        }
    }
}

void IpcChannel::reader_loop(const std::shared_ptr<State>& state) {
    rs_error_t close_reason = RS_ERR_DISCONNECTED;
    std::array<uint8_t, kIpcHeaderBytes> hdr_buf{};

    while (!state->stop_flag.load(std::memory_order_acquire)) {
        bool eof = false;
        if (!state->transport->read_exact(hdr_buf, state->stop_flag, eof)) {
            close_reason = state->local_close.load(std::memory_order_acquire)
                ? RS_ERR_CANCELLED
                : RS_ERR_DISCONNECTED;
            break;
        }

        IpcFrameHeader header;
        const IpcDecodeStatus hdr_status = IpcProtocol::decode_header(hdr_buf, header);
        if (hdr_status != IpcDecodeStatus::Valid) {
            state->protocol_error_count.fetch_add(1, std::memory_order_relaxed);
            state->stop_flag.store(true, std::memory_order_release);
            // Immediate clean close without echoing untrusted bytes.
            close_reason = RS_ERR_PROTOCOL;
            break;
        }

        const size_t body_len = static_cast<size_t>(header.payload_length);
        std::vector<uint8_t> auth_buf(kIpcHeaderBytes + body_len);
        const CleanseBuffer clear_wire{auth_buf};
        std::memcpy(auth_buf.data(), hdr_buf.data(), kIpcHeaderBytes);

        std::array<uint8_t, kIpcHmacBytes> mac_buf{};
        if (body_len > 0) {
            if (!state->transport->read_exact(
                    std::span<uint8_t>(auth_buf.data() + kIpcHeaderBytes, body_len),
                    state->stop_flag,
                    eof)) {
                close_reason = state->local_close.load(std::memory_order_acquire)
                    ? RS_ERR_CANCELLED
                    : RS_ERR_DISCONNECTED;
                break;
            }
        }
        if (!state->transport->read_exact(mac_buf, state->stop_flag, eof)) {
            close_reason = state->local_close.load(std::memory_order_acquire)
                ? RS_ERR_CANCELLED
                : RS_ERR_DISCONNECTED;
            break;
        }

        if (!IpcProtocol::verify_frame_hmac(auth_buf, mac_buf, state->config.session_secret)) {
            state->protocol_error_count.fetch_add(1, std::memory_order_relaxed);
            state->stop_flag.store(true, std::memory_order_release);
            // Immediate clean close without echoing untrusted bytes.
            close_reason = RS_ERR_PROTOCOL;
            break;
        }

        if (state->config.enforce_profile_uuid &&
            header.profile_uuid != state->config.expected_profile_uuid) {
            state->rejected_uuid_count.fetch_add(1, std::memory_order_relaxed);
            if (state->on_violation) {
                try {
                    state->on_violation(header, RS_ERR_PROFILE_ISOLATION, "profile_uuid_mismatch");
                } catch (...) {
                }
            }
            if (state->config.close_on_policy_violation) {
                state->stop_flag.store(true, std::memory_order_release);
                close_reason = RS_ERR_PROFILE_ISOLATION;
                break;
            }
            continue;
        }

        const uint64_t min_epoch = state->min_session_epoch.load(std::memory_order_acquire);
        if (header.session_epoch < min_epoch) {
            state->rejected_epoch_count.fetch_add(1, std::memory_order_relaxed);
            if (state->on_violation) {
                try {
                    state->on_violation(header, RS_ERR_PROTOCOL, "stale_session_epoch");
                } catch (...) {
                }
            }
            if (state->config.close_on_policy_violation) {
                state->stop_flag.store(true, std::memory_order_release);
                close_reason = RS_ERR_PROTOCOL;
                break;
            }
            continue;
        }

        IpcFrame frame;
        frame.header = header;
        if (body_len > 0) {
            frame.payload.assign(
                auth_buf.begin() + static_cast<std::ptrdiff_t>(kIpcHeaderBytes),
                auth_buf.end());
        }

        if (state->on_frame) {
            try {
                state->on_frame(std::move(frame));
            } catch (...) {
            }
        }
    }

    state->stop_flag.store(true, std::memory_order_release);
    if (state->transport) {
        state->transport->request_stop();
        std::lock_guard<std::mutex> wlock(state->write_mutex);
        state->transport->close();
    }
    notify_closed(state, close_reason);
}

} // namespace readysteam::transport::ipc
