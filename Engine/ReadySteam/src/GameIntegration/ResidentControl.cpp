// SPDX-License-Identifier: GPL-3.0-only
#include "GameIntegration/ResidentControl.hpp"

#include "Core/Crypto.hpp"
#include "Core/StringUtils.hpp"

#if defined(__APPLE__)
#  include "Darwin/DarwinUds.hpp"
#elif defined(__linux__)
#  include "Linux/LinuxUds.hpp"
#elif defined(_WIN32)
#  include "Windows/WindowsPipe.hpp"
#endif

#include <openssl/crypto.h>

#include <chrono>
#include <cstring>
#include <vector>

#if !defined(_WIN32)
#  include <cerrno>
#  include <fcntl.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <sys/un.h>
#  include <time.h>
#  include <unistd.h>
#endif

namespace readysteam::game_integration {

namespace {

uint64_t read_u64_be(const uint8_t* p) noexcept {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v = (v << 8) | static_cast<uint64_t>(p[i]);
    }
    return v;
}

void write_u64_be(uint8_t* p, uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((v >> (56 - i * 8)) & 0xFFu);
    }
}

bool is_hex_char(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

#if !defined(_WIN32)
int remaining_ms(const struct timespec& deadline) noexcept {
    struct timespec now{};
    if (::clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return -1;
    }
    const int64_t ns =
        (static_cast<int64_t>(deadline.tv_sec) - static_cast<int64_t>(now.tv_sec)) * 1000000000LL +
        (static_cast<int64_t>(deadline.tv_nsec) - static_cast<int64_t>(now.tv_nsec));
    if (ns <= 0) {
        return 0;
    }
    const int64_t ms = (ns + 999999LL) / 1000000LL;
    return ms > 600000 ? 600000 : static_cast<int>(ms);
}

struct timespec make_deadline(uint32_t timeout_ms) noexcept {
    struct timespec deadline{};
    (void)::clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += static_cast<time_t>(timeout_ms / 1000u);
    deadline.tv_nsec += static_cast<long>(timeout_ms % 1000u) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }
    return deadline;
}

enum class PosixIoResult {
    Ok,
    Timeout,
    Error,
};

PosixIoResult posix_read_exact(
    int fd,
    uint8_t* dst,
    size_t len,
    const struct timespec& deadline,
    int wake_fd = -1) noexcept {
    size_t off = 0;
    while (off < len) {
        const int rem = remaining_ms(deadline);
        if (rem <= 0) {
            return PosixIoResult::Timeout;
        }
        struct pollfd pfds[2]{};
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        nfds_t nfds = 1;
        if (wake_fd >= 0) {
            pfds[1].fd = wake_fd;
            pfds[1].events = POLLIN;
            nfds = 2;
        }
        const int rc = ::poll(pfds, nfds, rem);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return PosixIoResult::Error;
        }
        if (rc == 0) {
            return PosixIoResult::Timeout;
        }
        if (wake_fd >= 0 && (pfds[1].revents & (POLLIN | POLLHUP)) != 0) {
            return PosixIoResult::Error;
        }
        if ((pfds[0].revents & (POLLNVAL | POLLERR)) != 0 && (pfds[0].revents & POLLIN) == 0) {
            return PosixIoResult::Error;
        }
        const ssize_t n = ::recv(fd, dst + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return PosixIoResult::Error;
        }
        if (n == 0) {
            return PosixIoResult::Error;
        }
        off += static_cast<size_t>(n);
    }
    return PosixIoResult::Ok;
}

PosixIoResult posix_write_all(
    int fd,
    const uint8_t* src,
    size_t len,
    const struct timespec& deadline,
    int wake_fd = -1) noexcept {
    size_t off = 0;
    while (off < len) {
        const int rem = remaining_ms(deadline);
        if (rem <= 0) {
            return PosixIoResult::Timeout;
        }
        struct pollfd pfds[2]{};
        pfds[0].fd = fd;
        pfds[0].events = POLLOUT;
        nfds_t nfds = 1;
        if (wake_fd >= 0) {
            pfds[1].fd = wake_fd;
            pfds[1].events = POLLIN;
            nfds = 2;
        }
        const int rc = ::poll(pfds, nfds, rem);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return PosixIoResult::Error;
        }
        if (rc == 0) {
            return PosixIoResult::Timeout;
        }
        if (wake_fd >= 0 && (pfds[1].revents & (POLLIN | POLLHUP)) != 0) {
            return PosixIoResult::Error;
        }
#if defined(MSG_NOSIGNAL)
        const int send_flags = MSG_NOSIGNAL;
#else
        const int send_flags = 0;
#endif
        const ssize_t n = ::send(fd, src + off, len - off, send_flags);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return PosixIoResult::Error;
        }
        if (n == 0) {
            return PosixIoResult::Error;
        }
        off += static_cast<size_t>(n);
    }
    return PosixIoResult::Ok;
}
#endif

} // namespace

bool ResidentControlCodec::is_valid_hex_uuid32(std::string_view text) noexcept {
    if (text.size() != 32) {
        return false;
    }
    for (char c : text) {
        if (!is_hex_char(c)) {
            return false;
        }
    }
    return true;
}

bool ResidentControlCodec::is_valid_ipc_namespace(std::string_view ipc_namespace) noexcept {
    constexpr std::string_view kPrefix = "ReadyNative-";
    if (ipc_namespace.size() != kPrefix.size() + 32 || ipc_namespace.size() > 96) {
        return false;
    }
    if (ipc_namespace.substr(0, kPrefix.size()) != kPrefix) {
        return false;
    }
    return is_valid_hex_uuid32(ipc_namespace.substr(kPrefix.size()));
}

bool ResidentControlCodec::build_endpoint_name(
    std::string_view ipc_namespace,
    std::string_view prefix_nonce,
    std::string& out_name) {
    out_name.clear();
    if (!is_valid_ipc_namespace(ipc_namespace) || !is_valid_hex_uuid32(prefix_nonce)) {
        return false;
    }
    out_name = "ReadyResident-";
    out_name.append(ipc_namespace);
    out_name.push_back('-');
    out_name.append(prefix_nonce);
    return true;
}

bool ResidentControlCodec::build_platform_endpoint(
    std::string_view ipc_namespace,
    std::string_view prefix_nonce,
    std::string_view posix_runtime_dir,
    std::string& out_endpoint) {
    out_endpoint.clear();
    std::string name;
    if (!build_endpoint_name(ipc_namespace, prefix_nonce, name)) {
        return false;
    }
#if defined(_WIN32)
    (void)posix_runtime_dir;
    out_endpoint = R"(\\.\pipe\)" + name;
    return true;
#else
    if (posix_runtime_dir.empty()) {
        return false;
    }
    std::string dir(posix_runtime_dir);
    while (dir.size() > 1 && dir.back() == '/') {
        dir.pop_back();
    }
    std::string full = dir + "/" + name + ".sock";
    if (full.size() < sizeof(sockaddr_un::sun_path)) {
        out_endpoint = std::move(full);
        return true;
    }
    // Deterministically shorten within sun_path bounds while keeping ReadyResident- prefix.
    std::array<uint8_t, 32> digest{};
    core::sha256(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(name.data()), name.size()),
        digest);
    const std::string hex = core::hex_encode(digest, false);
    std::string compact = dir + "/ReadyResident-" + hex.substr(0, 32) + ".sock";
    if (compact.size() < sizeof(sockaddr_un::sun_path)) {
        out_endpoint = std::move(compact);
        return true;
    }
    std::string short_compact = dir + "/ReadyResident-" + hex.substr(0, 16) + ".sock";
    if (short_compact.size() < sizeof(sockaddr_un::sun_path)) {
        out_endpoint = std::move(short_compact);
        return true;
    }
    return false;
#endif
}

bool ResidentControlCodec::encode_control_frame(
    ResidentCommand command,
    uint64_t steam_id,
    std::array<uint8_t, kFrameBytes>& out_frame) noexcept {
    out_frame.fill(0);
    if ((command != ResidentCommand::Reconnect && command != ResidentCommand::Park) ||
        !core::is_valid_individual_steam_id(steam_id)) {
        return false;
    }
    const char* magic = (command == ResidentCommand::Park) ? "RDYP" : "RDYR";
    std::memcpy(out_frame.data(), magic, 4);
    write_u64_be(out_frame.data() + 4, steam_id);
    return true;
}

bool ResidentControlCodec::decode_control_frame(
    std::span<const uint8_t> bytes,
    uint64_t expected_steam_id,
    ResidentControlFrame& out_frame) noexcept {
    out_frame = ResidentControlFrame{};
    if (bytes.size() != kFrameBytes || !core::is_valid_individual_steam_id(expected_steam_id)) {
        return false;
    }
    ResidentCommand cmd = ResidentCommand::None;
    if (std::memcmp(bytes.data(), "RDYR", 4) == 0) {
        cmd = ResidentCommand::Reconnect;
    } else if (std::memcmp(bytes.data(), "RDYP", 4) == 0) {
        cmd = ResidentCommand::Park;
    } else {
        return false;
    }
    const uint64_t steam_id = read_u64_be(bytes.data() + 4);
    if (!core::is_valid_individual_steam_id(steam_id) || steam_id != expected_steam_id) {
        return false;
    }
    out_frame.command = cmd;
    out_frame.steam_id = steam_id;
    out_frame.epoch = 0;
    out_frame.has_epoch = false;
    return true;
}

bool ResidentControlCodec::encode_epoch_frame(
    ResidentCommand command,
    uint64_t steam_id,
    uint64_t session_epoch,
    std::array<uint8_t, kEpochFrameBytes>& out_frame) noexcept {
    out_frame.fill(0);
    if ((command != ResidentCommand::Reconnect && command != ResidentCommand::Park) ||
        !core::is_valid_individual_steam_id(steam_id) ||
        session_epoch == 0) {
        return false;
    }
    const char* magic = (command == ResidentCommand::Park) ? "RDYP" : "RDYR";
    std::memcpy(out_frame.data(), magic, 4);
    write_u64_be(out_frame.data() + 4, steam_id);
    write_u64_be(out_frame.data() + 12, session_epoch);
    return true;
}

bool ResidentControlCodec::decode_epoch_frame(
    std::span<const uint8_t> bytes,
    uint64_t expected_steam_id,
    uint64_t expected_epoch,
    ResidentControlFrame& out_frame) noexcept {
    out_frame = ResidentControlFrame{};
    if (bytes.size() != kEpochFrameBytes ||
        !core::is_valid_individual_steam_id(expected_steam_id) ||
        expected_epoch == 0) {
        return false;
    }
    ResidentCommand cmd = ResidentCommand::None;
    if (std::memcmp(bytes.data(), "RDYR", 4) == 0) {
        cmd = ResidentCommand::Reconnect;
    } else if (std::memcmp(bytes.data(), "RDYP", 4) == 0) {
        cmd = ResidentCommand::Park;
    } else {
        return false;
    }
    const uint64_t steam_id = read_u64_be(bytes.data() + 4);
    const uint64_t epoch = read_u64_be(bytes.data() + 12);
    if (!core::is_valid_individual_steam_id(steam_id) ||
        steam_id != expected_steam_id ||
        epoch == 0 ||
        epoch != expected_epoch) {
        return false;
    }
    out_frame.command = cmd;
    out_frame.steam_id = steam_id;
    out_frame.epoch = epoch;
    out_frame.has_epoch = true;
    return true;
}

ResidentControlServer::~ResidentControlServer() {
    stop();
}

bool ResidentControlServer::start(
    std::string endpoint_path,
    const ResidentControlConfig& config,
    CommandCallback on_command) {
    stop();
    if (endpoint_path.empty() || !core::is_valid_individual_steam_id(config.expected_steam_id)) {
        return false;
    }

#if !defined(_WIN32)
    int wake_fds[2]{-1, -1};
    if (::pipe(wake_fds) != 0) {
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        const int fd_flags = ::fcntl(wake_fds[i], F_GETFD);
        if (fd_flags >= 0) (void)::fcntl(wake_fds[i], F_SETFD, fd_flags | FD_CLOEXEC);
        const int fl = ::fcntl(wake_fds[i], F_GETFL);
        if (fl >= 0) (void)::fcntl(wake_fds[i], F_SETFL, fl | O_NONBLOCK);
    }
#  if defined(__APPLE__)
    const int listen_fd = platform::darwin::DarwinUds::listen_socket(endpoint_path, 8, 0600);
    if (listen_fd >= 0) {
        (void)platform::darwin::DarwinUds::set_nonblocking(listen_fd, true);
    }
#  else
    const int listen_fd = platform::linux_os::LinuxUds::listen_socket(endpoint_path, 8, 0600);
    if (listen_fd >= 0) {
        (void)platform::linux_os::LinuxUds::set_nonblocking(listen_fd, true);
    }
#  endif
    if (listen_fd < 0) {
        ::close(wake_fds[0]);
        ::close(wake_fds[1]);
        return false;
    }
    listen_fd_ = listen_fd;
    wake_pipe_[0] = wake_fds[0];
    wake_pipe_[1] = wake_fds[1];
#else
    // Publish the exclusive Windows pipe before reporting readiness. Keep the
    // same instance for subsequent reconnect/park requests.
    using platform::windows::WindowsPipe;
    const auto pipe = WindowsPipe::create_server_pipe(endpoint_path, 4096, true);
    if (!pipe || pipe == WindowsPipe::kInvalidHandle) return false;
    listen_pipe_ = pipe;
#endif

    endpoint_path_ = std::move(endpoint_path);
    config_ = config;
    on_command_ = std::move(on_command);
    current_epoch_.store(config.initial_epoch, std::memory_order_release);
    pending_command_.store(0, std::memory_order_release);
    pending_epoch_.store(0, std::memory_order_release);
    accepted_count_.store(0, std::memory_order_release);
    rejected_count_.store(0, std::memory_order_release);
    stop_requested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    try {
        worker_ = std::thread(&ResidentControlServer::accept_loop, this);
        return true;
    } catch (...) {
        stop();
        return false;
    }
}

void ResidentControlServer::stop() noexcept {
    stop_requested_.store(true, std::memory_order_release);
#if !defined(_WIN32)
    if (wake_pipe_[1] >= 0) {
        const uint8_t b = 1;
        (void)::write(wake_pipe_[1], &b, 1);
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (wake_pipe_[0] >= 0) {
        ::close(wake_pipe_[0]);
        wake_pipe_[0] = -1;
    }
    if (wake_pipe_[1] >= 0) {
        ::close(wake_pipe_[1]);
        wake_pipe_[1] = -1;
    }
    if (!endpoint_path_.empty()) {
        (void)::unlink(endpoint_path_.c_str());
    }
#else
    if (listen_pipe_) (void)CancelIoEx(static_cast<HANDLE>(listen_pipe_), nullptr);
    if (worker_.joinable()) worker_.join();
    if (listen_pipe_) {
        platform::windows::WindowsPipe::close_handle(listen_pipe_);
        listen_pipe_ = nullptr;
    }
#endif
    running_.store(false, std::memory_order_release);
}

void ResidentControlServer::set_epoch(uint64_t next_epoch) noexcept {
    uint64_t cur = current_epoch_.load(std::memory_order_acquire);
    while (next_epoch > cur &&
           !current_epoch_.compare_exchange_weak(cur, next_epoch, std::memory_order_acq_rel)) {
    }
    if (next_epoch == 0) {
        current_epoch_.store(0, std::memory_order_release);
    }
}

bool ResidentControlServer::take_request() noexcept {
    return take_command(0) != ResidentCommand::None;
}

ResidentCommand ResidentControlServer::take_command(uint64_t expected_epoch) noexcept {
    std::lock_guard<std::mutex> lock(cmd_mutex_);
    const int32_t raw = pending_command_.exchange(0, std::memory_order_acq_rel);
    const uint64_t rec_epoch = pending_epoch_.exchange(0, std::memory_order_acq_rel);
    if (raw == 0) {
        return ResidentCommand::None;
    }
    if (expected_epoch != 0 && rec_epoch != expected_epoch) {
        return ResidentCommand::None;
    }
    return static_cast<ResidentCommand>(raw);
}

void ResidentControlServer::handle_raw_request(std::span<const uint8_t> bytes, bool& out_accepted) {
    out_accepted = false;
    const uint64_t active_epoch = current_epoch_.load(std::memory_order_acquire);
    ResidentControlFrame frame{};
    bool valid = false;
    if (active_epoch != 0) {
        if (config_.require_epoch_trailer) {
            valid = ResidentControlCodec::decode_epoch_frame(
                bytes, config_.expected_steam_id, active_epoch, frame);
        } else {
            valid = ResidentControlCodec::decode_control_frame(
                bytes, config_.expected_steam_id, frame);
            frame.epoch = active_epoch;
        }
    }

    if (valid) {
        out_accepted = true;
        accepted_count_.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(cmd_mutex_);
            pending_command_.store(static_cast<int32_t>(frame.command), std::memory_order_release);
            pending_epoch_.store(frame.epoch, std::memory_order_release);
        }
        if (on_command_) {
            on_command_(frame.command, frame.epoch);
        }
    } else {
        rejected_count_.fetch_add(1, std::memory_order_relaxed);
    }
}

void ResidentControlServer::accept_loop() {
    const size_t frame_bytes = config_.require_epoch_trailer
        ? ResidentControlCodec::kEpochFrameBytes
        : ResidentControlCodec::kFrameBytes;
    const uint32_t io_timeout = config_.io_timeout_ms > 0
        ? config_.io_timeout_ms
        : ResidentControlCodec::kDefaultServerTimeoutMs;

#if !defined(_WIN32)
    while (!stop_requested_.load(std::memory_order_acquire)) {
        struct pollfd pfds[2]{};
        pfds[0].fd = listen_fd_;
        pfds[0].events = POLLIN;
        pfds[1].fd = wake_pipe_[0];
        pfds[1].events = POLLIN;

        const int rc = ::poll(pfds, 2, 200);
        if (stop_requested_.load(std::memory_order_acquire)) {
            break;
        }
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) {
            continue;
        }
        if ((pfds[1].revents & (POLLIN | POLLHUP)) != 0) {
            break;
        }
        if ((pfds[0].revents & POLLIN) == 0) {
            continue;
        }

#  if defined(__APPLE__)
        int client_fd = platform::darwin::DarwinUds::accept_client(listen_fd_, config_.require_same_uid);
        if (client_fd >= 0) {
            (void)platform::darwin::DarwinUds::set_nonblocking(client_fd, true);
        }
#  else
        int client_fd = platform::linux_os::LinuxUds::accept_client(listen_fd_, config_.require_same_uid);
        if (client_fd >= 0) {
            (void)platform::linux_os::LinuxUds::set_nonblocking(client_fd, true);
        }
#  endif
        if (client_fd < 0) {
            continue;
        }

        std::vector<uint8_t> buf(frame_bytes, 0);
        const struct timespec deadline = make_deadline(io_timeout);
        const PosixIoResult r_res = posix_read_exact(
            client_fd, buf.data(), buf.size(), deadline, wake_pipe_[0]);
        bool accepted = false;
        if (r_res == PosixIoResult::Ok) {
            handle_raw_request(buf, accepted);
            const uint8_t reply = accepted ? 1u : 0u;
            (void)posix_write_all(client_fd, &reply, 1, deadline, wake_pipe_[0]);
        } else {
            rejected_count_.fetch_add(1, std::memory_order_relaxed);
        }
        OPENSSL_cleanse(buf.data(), buf.size());
        ::close(client_fd);
    }
#else
    using platform::windows::WindowsPipe;
    const auto pipe = static_cast<WindowsPipe::Handle>(listen_pipe_);
    while (!stop_requested_.load(std::memory_order_acquire)) {
        if (!WindowsPipe::wait_for_client(pipe, std::chrono::milliseconds(200))) continue;
        if (stop_requested_.load(std::memory_order_acquire)) break;

        std::vector<uint8_t> buf(frame_bytes, 0);
        size_t offset = 0;
        bool read_ok = true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(io_timeout);
        while (offset < buf.size()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                read_ok = false;
                break;
            }
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
            size_t got = 0;
            bool eof = false;
            bool timed_out = false;
            if (!WindowsPipe::read_bounded(
                    pipe,
                    std::span<uint8_t>(buf.data() + offset, buf.size() - offset),
                    got,
                    rem,
                    eof,
                    timed_out) ||
                got == 0) {
                read_ok = false;
                break;
            }
            offset += got;
        }

        if (read_ok && offset == buf.size()) {
            bool accepted = false;
            handle_raw_request(buf, accepted);
            const uint8_t reply = accepted ? 1u : 0u;
            const auto now = std::chrono::steady_clock::now();
            const auto rem = (now < deadline)
                ? std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
                : std::chrono::milliseconds(200);
            if (WindowsPipe::write_all_bounded(pipe, std::span<const uint8_t>(&reply, 1), rem)) {
                // DisconnectNamedPipe discards unread bytes. Let the client
                // read the response and close, within the same request budget.
                const auto after_reply = std::chrono::steady_clock::now();
                if (after_reply < deadline && !stop_requested_.load(std::memory_order_acquire)) {
                    uint8_t ignored = 0;
                    size_t got = 0;
                    bool eof = false, timed_out = false;
                    (void)WindowsPipe::read_bounded(pipe, std::span<uint8_t>(&ignored, 1), got,
                        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - after_reply),
                        eof, timed_out);
                    OPENSSL_cleanse(&ignored, sizeof(ignored));
                }
            }
        } else {
            rejected_count_.fetch_add(1, std::memory_order_relaxed);
        }
        OPENSSL_cleanse(buf.data(), buf.size());
        DisconnectNamedPipe(pipe);
    }
#endif
    running_.store(false, std::memory_order_release);
}

ResidentClientStatus ResidentControlClient::send_command(
    std::string_view endpoint_path,
    ResidentCommand command,
    uint64_t steam_id,
    uint32_t timeout_ms,
    std::optional<uint64_t> session_epoch) noexcept {
    if (endpoint_path.empty() ||
        (command != ResidentCommand::Reconnect && command != ResidentCommand::Park) ||
        !core::is_valid_individual_steam_id(steam_id)) {
        return ResidentClientStatus::InvalidConfig;
    }
    if (session_epoch.has_value() && *session_epoch == 0) {
        return ResidentClientStatus::InvalidConfig;
    }

    std::array<uint8_t, ResidentControlCodec::kEpochFrameBytes> wire{};
    size_t wire_len = 0;
    if (session_epoch.has_value()) {
        if (!ResidentControlCodec::encode_epoch_frame(command, steam_id, *session_epoch, wire)) {
            return ResidentClientStatus::InvalidConfig;
        }
        wire_len = ResidentControlCodec::kEpochFrameBytes;
    } else {
        std::array<uint8_t, ResidentControlCodec::kFrameBytes> base{};
        if (!ResidentControlCodec::encode_control_frame(command, steam_id, base)) {
            return ResidentClientStatus::InvalidConfig;
        }
        std::memcpy(wire.data(), base.data(), base.size());
        OPENSSL_cleanse(base.data(), base.size());
        wire_len = ResidentControlCodec::kFrameBytes;
    }

    auto cleanse_wire = [&]() {
        OPENSSL_cleanse(wire.data(), wire.size());
    };

    const uint32_t eff_timeout = timeout_ms > 0 ? timeout_ms : ResidentControlCodec::kDefaultClientTimeoutMs;

#if !defined(_WIN32)
    std::string ep(endpoint_path);
#  if defined(__APPLE__)
    int fd = platform::darwin::DarwinUds::connect_socket(ep, true);
    if (fd >= 0) {
        (void)platform::darwin::DarwinUds::set_nonblocking(fd, true);
    }
#  else
    int fd = platform::linux_os::LinuxUds::connect_socket(ep, true);
    if (fd >= 0) {
        (void)platform::linux_os::LinuxUds::set_nonblocking(fd, true);
    }
#  endif
    if (fd < 0) {
        cleanse_wire();
        return ResidentClientStatus::IoError;
    }

    const struct timespec deadline = make_deadline(eff_timeout);
    const PosixIoResult w_res = posix_write_all(fd, wire.data(), wire_len, deadline);
    cleanse_wire();
    if (w_res != PosixIoResult::Ok) {
        ::close(fd);
        return w_res == PosixIoResult::Timeout ? ResidentClientStatus::Timeout : ResidentClientStatus::IoError;
    }

    uint8_t reply = 0;
    const PosixIoResult r_res = posix_read_exact(fd, &reply, 1, deadline);
    ::close(fd);
    if (r_res != PosixIoResult::Ok) {
        return r_res == PosixIoResult::Timeout ? ResidentClientStatus::Timeout : ResidentClientStatus::IoError;
    }
    return reply == 1u ? ResidentClientStatus::Accepted : ResidentClientStatus::Rejected;
#else
    using platform::windows::WindowsPipe;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(eff_timeout);
    WindowsPipe::Handle pipe = WindowsPipe::connect_client_pipe(
        std::string(endpoint_path),
        std::chrono::milliseconds(eff_timeout));
    if (pipe == WindowsPipe::kInvalidHandle) {
        cleanse_wire();
        return ResidentClientStatus::IoError;
    }

    auto rem_ms = [&]() -> std::chrono::milliseconds {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return std::chrono::milliseconds(0);
        return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    };

    const bool wrote = WindowsPipe::write_all_bounded(
        pipe, std::span<const uint8_t>(wire.data(), wire_len), rem_ms());
    cleanse_wire();
    if (!wrote) {
        WindowsPipe::close_handle(pipe);
        return rem_ms().count() == 0 ? ResidentClientStatus::Timeout : ResidentClientStatus::IoError;
    }

    uint8_t reply = 0;
    size_t got = 0;
    bool eof = false;
    bool timed_out = false;
    const bool read_ok = WindowsPipe::read_bounded(
        pipe, std::span<uint8_t>(&reply, 1), got, rem_ms(), eof, timed_out);
    WindowsPipe::close_handle(pipe);
    if (!read_ok || got != 1) {
        return timed_out ? ResidentClientStatus::Timeout : ResidentClientStatus::IoError;
    }
    return reply == 1u ? ResidentClientStatus::Accepted : ResidentClientStatus::Rejected;
#endif
}

} // namespace readysteam::game_integration
