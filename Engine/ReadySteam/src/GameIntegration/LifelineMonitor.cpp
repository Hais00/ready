// SPDX-License-Identifier: GPL-3.0-only
#include "GameIntegration/LifelineMonitor.hpp"

#include <openssl/crypto.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <fcntl.h>
#  include <poll.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace readysteam::game_integration {

namespace {

uint32_t read_u32_be(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

void write_u32_be(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

bool parse_strict_positive_int(const char* s, long long min_val, long long max_val, long long& out) noexcept {
    if (s == nullptr || *s == '\0') {
        return false;
    }
    char* end = nullptr;
    errno = 0;
    const long long val = std::strtoll(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || val < min_val || val > max_val) {
        return false;
    }
    out = val;
    return true;
}

} // namespace

LifelineMonitor::~LifelineMonitor() {
    stop();
}

bool LifelineMonitor::encode_rdya_frame(
    uint32_t app_id,
    uint32_t request_id,
    std::array<uint8_t, kCommandFrameBytes>& out_frame) noexcept {
    out_frame.fill(0);
    if (app_id == 0 || app_id == std::numeric_limits<uint32_t>::max() || request_id == 0) {
        return false;
    }
    std::memcpy(out_frame.data(), "RDYA", 4);
    write_u32_be(out_frame.data() + 4, app_id);
    write_u32_be(out_frame.data() + 8, request_id);
    return true;
}

bool LifelineMonitor::encode_rdyp_frame(
    uint32_t persona_state,
    std::array<uint8_t, kCommandFrameBytes>& out_frame) noexcept {
    out_frame.fill(0);
    if (persona_state < 1 || persona_state > 7) {
        return false;
    }
    std::memcpy(out_frame.data(), "RDYP", 4);
    write_u32_be(out_frame.data() + 4, persona_state);
    write_u32_be(out_frame.data() + 8, 0u);
    return true;
}

bool LifelineMonitor::decode_command_frame(
    std::span<const uint8_t> bytes,
    LifelineCommand& out_command) noexcept {
    out_command = LifelineCommand{};
    if (bytes.size() != kCommandFrameBytes) {
        return false;
    }
    const uint32_t arg1 = read_u32_be(bytes.data() + 4);
    const uint32_t arg2 = read_u32_be(bytes.data() + 8);
    if (std::memcmp(bytes.data(), "RDYA", 4) == 0) {
        if (arg1 == 0 || arg1 == std::numeric_limits<uint32_t>::max() || arg2 == 0) {
            return false;
        }
        out_command.kind = LifelineCommandKind::ActivateApp;
        out_command.app_id = arg1;
        out_command.request_id = arg2;
        return true;
    }
    if (std::memcmp(bytes.data(), "RDYP", 4) == 0) {
        if (arg1 < 1 || arg1 > 7 || arg2 != 0) {
            return false;
        }
        out_command.kind = LifelineCommandKind::SetPersona;
        out_command.persona_state = arg1;
        return true;
    }
    return false;
}

#if !defined(_WIN32)

bool LifelineMonitor::resolve_env_fd(int& out_fd) noexcept {
    out_fd = -1;
    const char* env_fd = std::getenv("READY_STEAM_LIFELINE_FD");
    if (env_fd == nullptr) {
        return false;
    }
    long long parsed = -1;
    if (!parse_strict_positive_int(env_fd, 3, std::numeric_limits<int>::max(), parsed)) {
        return false;
    }
    out_fd = static_cast<int>(parsed);
    return true;
}

bool LifelineMonitor::start_from_fd(
    int fd,
    const LifelineConfig& config,
    LifelineCallbacks callbacks) {
    stop();
    if (fd < 0) {
        return false;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        return false;
    }
    if (config.require_pipe && !S_ISFIFO(st.st_mode)) {
        return false;
    }
    if (st.st_uid != ::getuid()) {
        return false;
    }

    const int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0) {
        return false;
    }
    if (config.require_read_only && (flags & O_ACCMODE) != O_RDONLY) {
        return false;
    }
    if (!config.require_read_only && (flags & O_ACCMODE) == O_WRONLY) {
        return false;
    }

    int wake_fds[2]{-1, -1};
    if (::pipe(wake_fds) != 0) {
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        const int fd_flags = ::fcntl(wake_fds[i], F_GETFD);
        if (fd_flags >= 0) {
            (void)::fcntl(wake_fds[i], F_SETFD, fd_flags | FD_CLOEXEC);
        }
        const int fl = ::fcntl(wake_fds[i], F_GETFL);
        if (fl >= 0) {
            (void)::fcntl(wake_fds[i], F_SETFL, fl | O_NONBLOCK);
        }
    }

    int adopted_fd = fd;
    if (!config.take_ownership) {
        adopted_fd = ::fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (adopted_fd < 0) {
            ::close(wake_fds[0]);
            ::close(wake_fds[1]);
            return false;
        }
    } else {
        const int fd_flags = ::fcntl(adopted_fd, F_GETFD);
        if (fd_flags >= 0) {
            (void)::fcntl(adopted_fd, F_SETFD, fd_flags | FD_CLOEXEC);
        }
    }

    const int adopted_flags = ::fcntl(adopted_fd, F_GETFL);
    bool restore_fl = false;
    if (adopted_flags >= 0 && (adopted_flags & O_NONBLOCK) == 0) {
        if (::fcntl(adopted_fd, F_SETFL, adopted_flags | O_NONBLOCK) != 0) {
            ::close(wake_fds[0]);
            ::close(wake_fds[1]);
            if (!config.take_ownership) {
                ::close(adopted_fd);
            }
            return false;
        }
        restore_fl = config.take_ownership;
    }

    config_ = config;
    callbacks_ = std::move(callbacks);
    lifeline_fd_ = adopted_fd;
    wake_pipe_[0] = wake_fds[0];
    wake_pipe_[1] = wake_fds[1];
    saved_flags_ = adopted_flags;
    restore_flags_ = restore_fl;

    stop_requested_.store(false, std::memory_order_release);
    eof_observed_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    stop_reason_.store(0, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    worker_ = std::thread(&LifelineMonitor::monitor_loop, this);
    return true;
}

#else // _WIN32

bool LifelineMonitor::resolve_env_handle(void*& out_handle) noexcept {
    out_handle = nullptr;
    const char* raw = std::getenv("READY_STEAM_LIFELINE_HANDLE");
    if (raw == nullptr || *raw == '\0') {
        raw = std::getenv("READY_STEAM_LIFELINE");
    }
    if (raw == nullptr || *raw == '\0') {
        return false;
    }
    long long parsed = 0;
    if (!parse_strict_positive_int(raw, 1, std::numeric_limits<intptr_t>::max(), parsed)) {
        return false;
    }
    HANDLE h = reinterpret_cast<HANDLE>(static_cast<intptr_t>(parsed));
    if (h == nullptr || h == INVALID_HANDLE_VALUE || GetFileType(h) != FILE_TYPE_PIPE) {
        return false;
    }
    out_handle = h;
    return true;
}

bool LifelineMonitor::capture_wine_stderr_handle(void*& out_handle) noexcept {
    out_handle = nullptr;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) {
        return false;
    }
    if (GetProcAddress(ntdll, "wine_get_version") == nullptr) {
        return false;
    }
    HANDLE err_h = GetStdHandle(STD_ERROR_HANDLE);
    if (err_h == nullptr || err_h == INVALID_HANDLE_VALUE || GetFileType(err_h) != FILE_TYPE_PIPE) {
        return false;
    }
    using WineFdToHandleFn = int(__cdecl*)(int fd, unsigned int access, unsigned int attributes, HANDLE* out_h);
    auto fn = reinterpret_cast<WineFdToHandleFn>(GetProcAddress(ntdll, "wine_server_fd_to_handle"));
    if (fn == nullptr) {
        return false;
    }
    HANDLE imported = nullptr;
    const int status = fn(2, GENERIC_READ | SYNCHRONIZE, 0, &imported);
    if (status != 0 || imported == nullptr || imported == INVALID_HANDLE_VALUE ||
        GetFileType(imported) != FILE_TYPE_PIPE) {
        if (imported != nullptr && imported != INVALID_HANDLE_VALUE) {
            CloseHandle(imported);
        }
        return false;
    }
    out_handle = imported;
    return true;
}

bool LifelineMonitor::start_from_native_handle(
    void* handle,
    const LifelineConfig& config,
    LifelineCallbacks callbacks) {
    stop();
    HANDLE h = static_cast<HANDLE>(handle);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        return false;
    }
    if (config.require_pipe && GetFileType(h) != FILE_TYPE_PIPE) {
        return false;
    }

    HANDLE adopted = h;
    if (!config.take_ownership) {
        HANDLE dup = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            return false;
        }
        adopted = dup;
    }

    config_ = config;
    callbacks_ = std::move(callbacks);
    lifeline_handle_ = adopted;

    stop_requested_.store(false, std::memory_order_release);
    eof_observed_.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
    stop_reason_.store(0, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    worker_ = std::thread(&LifelineMonitor::monitor_loop, this);
    return true;
}

#endif

bool LifelineMonitor::start_from_env(
    const LifelineConfig& config,
    LifelineCallbacks callbacks) {
#if !defined(_WIN32)
    int fd = -1;
    if (!resolve_env_fd(fd)) {
        return false;
    }
    return start_from_fd(fd, config, std::move(callbacks));
#else
    void* handle = nullptr;
    if (!resolve_env_handle(handle)) {
        if (!capture_wine_stderr_handle(handle)) {
            return false;
        }
        LifelineConfig wine_cfg = config;
        wine_cfg.take_ownership = true;
        return start_from_native_handle(handle, wine_cfg, std::move(callbacks));
    }
    return start_from_native_handle(handle, config, std::move(callbacks));
#endif
}

void LifelineMonitor::mark_active() noexcept {
    active_.store(true, std::memory_order_release);
}

bool LifelineMonitor::wait_for_eof(uint32_t timeout_ms) noexcept {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(
        lock,
        std::chrono::milliseconds(timeout_ms),
        [this]() {
            return eof_observed_.load(std::memory_order_acquire) ||
                   stop_reason_.load(std::memory_order_acquire) != 0;
        });
}

void LifelineMonitor::stop() noexcept {
    stop_requested_.store(true, std::memory_order_release);
#if !defined(_WIN32)
    if (wake_pipe_[1] >= 0) {
        const uint8_t wake = 1;
        (void)::write(wake_pipe_[1], &wake, 1);
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    if (wake_pipe_[0] >= 0) {
        ::close(wake_pipe_[0]);
        wake_pipe_[0] = -1;
    }
    if (wake_pipe_[1] >= 0) {
        ::close(wake_pipe_[1]);
        wake_pipe_[1] = -1;
    }
    if (lifeline_fd_ >= 0) {
        if (restore_flags_ && saved_flags_ >= 0) {
            (void)::fcntl(lifeline_fd_, F_SETFL, saved_flags_);
        }
        // Duplicated when take_ownership == false, so always close our own descriptor.
        ::close(lifeline_fd_);
        lifeline_fd_ = -1;
    }
    saved_flags_ = -1;
    restore_flags_ = false;
#else
    HANDLE h = static_cast<HANDLE>(lifeline_handle_);
    if (h != nullptr && h != INVALID_HANDLE_VALUE) {
        CancelIoEx(h, nullptr);
    }
    if (worker_.joinable()) {
        CancelSynchronousIo(worker_.native_handle());
        worker_.join();
    }
    if (h != nullptr && h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        lifeline_handle_ = nullptr;
    }
#endif
    running_.store(false, std::memory_order_release);
    cv_.notify_all();
}

void LifelineMonitor::trigger_teardown(int reason_code, bool from_eof) {
    int expected = 0;
    const bool first = stop_reason_.compare_exchange_strong(expected, reason_code, std::memory_order_acq_rel);
    if (from_eof) {
        eof_observed_.store(true, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_.store(false, std::memory_order_release);
    }
    cv_.notify_all();
    if (first && callbacks_.on_teardown) {
        callbacks_.on_teardown(reason_code);
    }
}

void LifelineMonitor::monitor_loop() {
    const auto started = std::chrono::steady_clock::now();
    std::array<uint8_t, kCommandFrameBytes> command{};
    size_t used = 0;

#if !defined(_WIN32)
    while (!stop_requested_.load(std::memory_order_acquire)) {
        struct pollfd pfds[2]{};
        pfds[0].fd = lifeline_fd_;
        pfds[0].events = POLLIN;
        pfds[1].fd = wake_pipe_[0];
        pfds[1].events = POLLIN;

        const int timeout_ms = static_cast<int>(config_.poll_interval_ms > 0 ? config_.poll_interval_ms : 50u);
        const int rc = ::poll(pfds, 2, timeout_ms);
        if (stop_requested_.load(std::memory_order_acquire)) {
            break;
        }
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            OPENSSL_cleanse(command.data(), command.size());
            trigger_teardown(kReasonProtocolError, false);
            return;
        }
        if (rc > 0) {
            if ((pfds[1].revents & (POLLIN | POLLHUP)) != 0) {
                break;
            }
            if ((pfds[0].revents & POLLNVAL) != 0) {
                OPENSSL_cleanse(command.data(), command.size());
                trigger_teardown(kReasonProtocolError, false);
                return;
            }
            if ((pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                const ssize_t n = ::read(
                    lifeline_fd_,
                    command.data() + used,
                    command.size() - used);
                if (n == 0) {
                    OPENSSL_cleanse(command.data(), command.size());
                    trigger_teardown(kReasonParentEof, true);
                    return;
                }
                if (n > 0) {
                    used += static_cast<size_t>(n);
                    if (!config_.allow_resident_commands) {
                        OPENSSL_cleanse(command.data(), command.size());
                        trigger_teardown(kReasonProtocolError, false);
                        return;
                    }
                    if (used == command.size()) {
                        LifelineCommand decoded{};
                        const bool ok = decode_command_frame(command, decoded);
                        OPENSSL_cleanse(command.data(), command.size());
                        used = 0;
                        if (!ok) {
                            trigger_teardown(kReasonProtocolError, false);
                            return;
                        }
                        if (decoded.kind == LifelineCommandKind::ActivateApp && callbacks_.on_activate_app) {
                            callbacks_.on_activate_app(decoded.app_id, decoded.request_id);
                        } else if (decoded.kind == LifelineCommandKind::SetPersona && callbacks_.on_persona_state) {
                            callbacks_.on_persona_state(decoded.persona_state);
                        }
                    }
                } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                    OPENSSL_cleanse(command.data(), command.size());
                    trigger_teardown(kReasonProtocolError, false);
                    return;
                }
            }
        }

        if (config_.startup_timeout_ms > 0 && !active_.load(std::memory_order_acquire)) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started);
            if (elapsed.count() >= static_cast<int64_t>(config_.startup_timeout_ms)) {
                OPENSSL_cleanse(command.data(), command.size());
                trigger_teardown(kReasonStartupTimeout, false);
                return;
            }
        }
    }
#else
    HANDLE h = static_cast<HANDLE>(lifeline_handle_);
    while (!stop_requested_.load(std::memory_order_acquire)) {
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>(command.size() - used);
        if (!ReadFile(h, command.data() + used, want, &got, nullptr)) {
            const DWORD err = GetLastError();
            OPENSSL_cleanse(command.data(), command.size());
            if (stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
            if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF) {
                trigger_teardown(kReasonParentEof, true);
            } else {
                trigger_teardown(kReasonProtocolError, false);
            }
            return;
        }
        if (got == 0) {
            OPENSSL_cleanse(command.data(), command.size());
            trigger_teardown(kReasonParentEof, true);
            return;
        }
        used += static_cast<size_t>(got);
        if (!config_.allow_resident_commands) {
            OPENSSL_cleanse(command.data(), command.size());
            trigger_teardown(kReasonProtocolError, false);
            return;
        }
        if (used == command.size()) {
            LifelineCommand decoded{};
            const bool ok = decode_command_frame(command, decoded);
            OPENSSL_cleanse(command.data(), command.size());
            used = 0;
            if (!ok) {
                trigger_teardown(kReasonProtocolError, false);
                return;
            }
            if (decoded.kind == LifelineCommandKind::ActivateApp && callbacks_.on_activate_app) {
                callbacks_.on_activate_app(decoded.app_id, decoded.request_id);
            } else if (decoded.kind == LifelineCommandKind::SetPersona && callbacks_.on_persona_state) {
                callbacks_.on_persona_state(decoded.persona_state);
            }
        }
        if (config_.startup_timeout_ms > 0 && !active_.load(std::memory_order_acquire)) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started);
            if (elapsed.count() >= static_cast<int64_t>(config_.startup_timeout_ms)) {
                OPENSSL_cleanse(command.data(), command.size());
                trigger_teardown(kReasonStartupTimeout, false);
                return;
            }
        }
    }
#endif

    OPENSSL_cleanse(command.data(), command.size());
    running_.store(false, std::memory_order_release);
}

} // namespace readysteam::game_integration
