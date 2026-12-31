// SPDX-License-Identifier: GPL-3.0-only
#include "HostPlatform.hpp"

#include "Core/Crypto.hpp"
#include "Core/StringUtils.hpp"
#include "GameIntegration/GameSessionLease.hpp"
#include "GameIntegration/LifelineMonitor.hpp"
#include "GameIntegration/ResidentControl.hpp"
#include "IpcProtocol.hpp"
#include "IpcServer.hpp"
#include "IpcSessionBridge.hpp"
#include "Session/SessionManager.hpp"

#include <ReadySteam/ReadySteamVersion.h>

#include <openssl/crypto.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <span>
#include <thread>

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

namespace readysteam::host {

namespace {

std::string env_or_empty(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string{};
}

bool read_private_pipe(std::span<uint8_t> destination, uint32_t timeout_ms) {
    constexpr auto capacity = transport::ipc::kIpcSecretBytes + 1;
    if (destination.empty() || destination.size() >= capacity) return false;
    const auto limit = destination.size() + 1;
#if defined(_WIN32)
    const auto input = GetStdHandle(STD_INPUT_HANDLE);
    if (!input || input == INVALID_HANDLE_VALUE || GetFileType(input) != FILE_TYPE_PIPE) return false;

    struct ReadState {
        std::array<uint8_t, capacity> bytes{};
        std::mutex mutex;
        std::condition_variable done;
        bool finished{false};
        bool valid{false};
        ~ReadState() { OPENSSL_cleanse(bytes.data(), bytes.size()); }
    };
    auto state = std::make_shared<ReadState>();
    // Wine's imported Unix pipe can reject PeekNamedPipe despite permitting a
    // normal read. Use the same bounded blocking-reader pattern as RDYAUTH1.
    std::thread reader([input, state, limit] {
        std::size_t offset = 0;
        bool eof = false;
        while (offset < limit) {
            DWORD count = 0;
            if (!ReadFile(input, state->bytes.data() + offset, static_cast<DWORD>(limit - offset),
                          &count, nullptr)) {
                const auto error = GetLastError();
                eof = error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF;
                break;
            }
            if (count == 0) { eof = true; break; }
            offset += count;
        }
        {
            std::lock_guard lock(state->mutex);
            state->valid = eof && offset + 1 == limit;
            state->finished = true;
        }
        state->done.notify_one();
    });
    std::unique_lock lock(state->mutex);
    if (!state->done.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                              [&] { return state->finished; })) {
        lock.unlock();
        CancelSynchronousIo(reader.native_handle());
        reader.detach();
        return false;
    }
    const bool valid = state->valid;
    if (valid) std::copy_n(state->bytes.begin(), destination.size(), destination.begin());
    lock.unlock();
    reader.join();
    return valid;
#else
    struct stat input_info{};
    if (::fstat(STDIN_FILENO, &input_info) != 0 || !S_ISFIFO(input_info.st_mode)) return false;
    std::array<uint8_t, capacity> buffer{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::size_t offset = 0;
    bool eof = false;
    while (offset < limit && std::chrono::steady_clock::now() < deadline) {
        struct pollfd fd{STDIN_FILENO, POLLIN, 0};
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        const int timeout = static_cast<int>(std::max<int64_t>(0, remaining.count()));
        const auto ready = ::poll(&fd, 1, timeout);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) break;
        const auto count = ::read(STDIN_FILENO, buffer.data() + offset, limit - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) break;
        if (count == 0) { eof = true; break; }
        offset += static_cast<std::size_t>(count);
    }
    const bool valid = eof && offset == destination.size();
    if (valid) std::copy_n(buffer.begin(), offset, destination.begin());
    OPENSSL_cleanse(buffer.data(), buffer.size());
    return valid;
#endif
}

bool private_worker_endpoint(std::string_view endpoint) {
#if defined(_WIN32)
    // WindowsPipe applies the current user's DACL and denies remote connections.
    return endpoint.starts_with(R"(\\.\pipe\)");
#else
    const auto path = std::filesystem::path(endpoint);
    if (!path.is_absolute() || path != path.lexically_normal()) return false;
    const auto parent = path.parent_path();
    std::error_code error;
    if (std::filesystem::canonical(parent, error) != parent || error) return false;
    struct stat info{};
    if (::lstat(parent.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) ||
        info.st_uid != ::geteuid() || (info.st_mode & 0777) != 0700) return false;
    return ::lstat(path.c_str(), &info) != 0 && errno == ENOENT;
#endif
}

} // namespace

StatusWriter::~StatusWriter() {
    close();
}

bool StatusWriter::init(bool redirect_stdio) {
    close();
#if defined(_WIN32)
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out == nullptr || out == INVALID_HANDLE_VALUE) {
        return false;
    }
    HANDLE dup_out = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), out, GetCurrentProcess(), &dup_out, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        return false;
    }
    if (redirect_stdio) {
        HANDLE nul = CreateFileW(
            L"NUL",
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
        if (nul == INVALID_HANDLE_VALUE) {
            CloseHandle(dup_out);
            return false;
        }
        const DWORD std_kinds[2] = {STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
        for (DWORD kind : std_kinds) {
            HANDLE redir = nullptr;
            if (!DuplicateHandle(GetCurrentProcess(), nul, GetCurrentProcess(), &redir, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                CloseHandle(nul);
                CloseHandle(dup_out);
                return false;
            }
            HANDLE old = GetStdHandle(kind);
            if (!SetStdHandle(kind, redir)) {
                CloseHandle(redir);
                CloseHandle(nul);
                CloseHandle(dup_out);
                return false;
            }
            if (old != nullptr && old != INVALID_HANDLE_VALUE) {
                CloseHandle(old);
            }
        }
        CloseHandle(nul);
    }
    status_handle_ = dup_out;
    owns_fd_ = true;
    initialized_ = true;
    return true;
#else
    const int dup_fd = ::fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    if (dup_fd < 0) {
        return false;
    }
    if (redirect_stdio) {
        const int devnull = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devnull < 0) {
            ::close(dup_fd);
            return false;
        }
        if (::dup2(devnull, STDOUT_FILENO) < 0 || ::dup2(devnull, STDERR_FILENO) < 0) {
            ::close(devnull);
            ::close(dup_fd);
            return false;
        }
        if (devnull > 2) {
            ::close(devnull);
        }
    }
    status_fd_ = dup_fd;
    owns_fd_ = true;
    initialized_ = true;
    return true;
#endif
}

void StatusWriter::emit(const nlohmann::json& event) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        return;
    }
    std::string line = event.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    line.push_back('\n');
#if defined(_WIN32)
    HANDLE h = static_cast<HANDLE>(status_handle_);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        return;
    }
    size_t off = 0;
    while (off < line.size()) {
        DWORD wrote = 0;
        const DWORD chunk = static_cast<DWORD>(line.size() - off);
        if (!WriteFile(h, line.data() + off, chunk, &wrote, nullptr) || wrote == 0) {
            break;
        }
        off += static_cast<size_t>(wrote);
    }
#else
    if (status_fd_ < 0) {
        return;
    }
    size_t off = 0;
    while (off < line.size()) {
        const ssize_t n = ::write(status_fd_, line.data() + off, line.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) {
            break;
        }
        off += static_cast<size_t>(n);
    }
#endif
}

void StatusWriter::close() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_) {
        return;
    }
#if defined(_WIN32)
    HANDLE h = static_cast<HANDLE>(status_handle_);
    if (owns_fd_ && h != nullptr && h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
    status_handle_ = nullptr;
#else
    if (owns_fd_ && status_fd_ >= 0) {
        ::close(status_fd_);
    }
    status_fd_ = -1;
#endif
    owns_fd_ = false;
    initialized_ = false;
}

HostEnvironment HostPlatform::read_environment() {
    HostEnvironment env;
    env.wine_selected = (env_or_empty("READY_STEAM_WINE_BOUNDARY") == "session-seatbelt-v2");
    env.cached_first_candidate =
        env.wine_selected &&
        (env_or_empty("READY_STEAM_WINE_LOGIN_POLICY") == "cached-first-candidate-v1");
    const std::string cred_mode = env_or_empty("READY_STEAM_WINE_CREDENTIAL_MODE");
    env.cached_explicit_reuse = env.cached_first_candidate && (cred_mode == "reuse");
    env.cached_fresh_credential = env.cached_first_candidate && (cred_mode == "fresh");

    env.ipc_namespace = env_or_empty("steam_master_ipc_name_override");
    if (env.ipc_namespace.empty()) {
        env.ipc_namespace = env_or_empty("READY_STEAM_IPC_NAMESPACE");
    }
    env.wine_prefix_nonce = env_or_empty("READY_STEAM_WINE_PREFIX_NONCE");
    env.private_registry_selector = env_or_empty("READY_STEAM_PRIVATE_REGISTRY");
    env.ipc_socket_path = env_or_empty("READY_STEAM_IPC_SOCKET");

    std::string rt = env_or_empty("READY_STEAM_RESIDENT_DIR");
    if (rt.empty()) {
        rt = env_or_empty("XDG_RUNTIME_DIR");
    }
    if (rt.empty()) {
        std::error_code ec;
        auto tmp = std::filesystem::temp_directory_path(ec);
        if (!ec) {
            rt = tmp.string();
        }
    }
    env.resident_runtime_dir = std::move(rt);
    return env;
}

game_integration::HostRuntimeArch HostPlatform::current_runtime_arch() noexcept {
#if defined(__aarch64__) || defined(_M_ARM64)
#  if defined(_M_ARM64EC)
    return game_integration::HostRuntimeArch::Arm64EC;
#  else
    return game_integration::HostRuntimeArch::Arm64;
#  endif
#elif defined(__x86_64__) || defined(_M_X64)
    return game_integration::HostRuntimeArch::X86_64;
#elif defined(__i386__) || defined(_M_IX86)
    return game_integration::HostRuntimeArch::X86;
#else
    return game_integration::HostRuntimeArch::Unknown;
#endif
}

uint32_t HostPlatform::current_pid() noexcept {
#if defined(_WIN32)
    return static_cast<uint32_t>(GetCurrentProcessId());
#else
    return static_cast<uint32_t>(::getpid());
#endif
}

bool HostPlatform::read_stdin_8_bytes(uint8_t out_bytes[8], uint32_t timeout_ms) noexcept {
    if (out_bytes == nullptr) {
        return false;
    }
#if !defined(_WIN32)
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    size_t off = 0;
    while (off < 8) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return false;
        }
        const int rem = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count() + 1);
        struct pollfd pfd{};
        pfd.fd = STDIN_FILENO;
        pfd.events = POLLIN;
        const int rc = ::poll(&pfd, 1, rem);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (rc == 0) {
            return false;
        }
        const ssize_t n = ::read(STDIN_FILENO, out_bytes + off, 8 - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        off += static_cast<size_t>(n);
    }
    return true;
#else
    try {
        return read_private_pipe(std::span<uint8_t>(out_bytes, 8), timeout_ms);
    } catch (...) {
        OPENSSL_cleanse(out_bytes, 8);
        return false;
    }
#endif
}

bool HostPlatform::read_private_stdin(std::span<uint8_t> output, uint32_t timeout_ms) {
    return read_private_pipe(output, timeout_ms);
}

int HostPlatform::run_rdsm_ipc_worker(
    std::string_view endpoint_path, StatusWriter& status, std::string_view private_profile) {
    if (endpoint_path.empty()) {
        status.emit({
            {"stage", "ipc_worker_failed"},
            {"reason", "missing_endpoint"},
        });
        return 2;
    }

    transport::ipc::IpcServerConfig srv_cfg;
    srv_cfg.require_same_uid = true;
    srv_cfg.initial_session_epoch = 1;

    const bool private_worker = !private_profile.empty();
    std::array<uint8_t, 16> profile_uuid{};
    const bool ready = private_worker
        ? core::parse_uuid(private_profile, profile_uuid) && profile_uuid != std::array<uint8_t, 16>{} &&
              private_worker_endpoint(endpoint_path) && read_private_stdin(srv_cfg.session_secret, 5000)
        : transport::ipc::IpcProtocol::generate_session_secret(srv_cfg.session_secret);
    if (!ready) {
        OPENSSL_cleanse(srv_cfg.session_secret.data(), srv_cfg.session_secret.size());
        status.emit({{"stage", "ipc_worker_failed"}, {"reason", "private_channel_invalid"}});
        return 3;
    }
    srv_cfg.profile_uuid = profile_uuid;
    srv_cfg.enforce_profile_uuid = true;

    transport::ipc::IpcServer server(srv_cfg);
    OPENSSL_cleanse(srv_cfg.session_secret.data(), srv_cfg.session_secret.size());

    session::RuntimeConfig rt_cfg;
    rt_cfg.transport_mode = RS_TRANSPORT_DIRECT;
    rt_cfg.device_friendly_name = "ReadySteamHost";
    auto manager = std::make_shared<session::SessionManager>(rt_cfg, RS_LOG_WARN, nullptr, nullptr);

    session::ProfileSessionConfig sess_cfg;
    sess_cfg.profile_uuid = profile_uuid;
    sess_cfg.generation_uuid = profile_uuid;
    sess_cfg.heartbeat_interval_sec = 15;
    sess_cfg.request_timeout_sec = 30;

    rs_error_t disp_err = RS_OK;
    auto dispatcher = transport::ipc::IpcSessionDispatcher::create(
        manager, std::move(sess_cfg), &server, &disp_err);
    if (!dispatcher || disp_err != RS_OK) {
        status.emit({
            {"stage", "ipc_worker_failed"},
            {"reason", "dispatcher_init_failed"},
        });
        return 3;
    }

    std::atomic<bool> stop_flag{false};

    game_integration::LifelineMonitor lifeline;
    game_integration::LifelineConfig life_cfg;
    life_cfg.require_pipe = true;
    life_cfg.allow_resident_commands = false;
    const bool has_lifeline = lifeline.start_from_env(life_cfg, {
        .on_teardown = [&](int) { stop_flag.store(true, std::memory_order_release); },
    });

    if (private_worker && !has_lifeline) {
        status.emit({{"stage", "ipc_worker_failed"}, {"reason", "lifeline_missing"}});
        return 3;
    }
    if (!server.start_listen(std::string(endpoint_path))) {
        dispatcher->stop();
        manager->shutdown();
        status.emit({
            {"stage", "ipc_worker_failed"},
            {"reason", "listen_failed"},
        });
        return 4;
    }

    status.emit({
        {"stage", "ipc_worker_ready"},
        {"protocol", "RDSM"},
        {"endpoint", std::string(endpoint_path)},
        {"pid", current_pid()},
        {"lifelineAttached", has_lifeline},
        {"privateIpcKeySupplied", private_worker},
        {"credentialsRead", false},
    });

    if (has_lifeline) {
        while (!stop_flag.load(std::memory_order_acquire) && !lifeline.eof_observed()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    } else {
        // Bounded idle when no lifeline is attached (e.g., smoke check)
        for (int i = 0; i < 40 && !stop_flag.load(std::memory_order_acquire); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

    lifeline.stop();
    dispatcher->stop();
    server.stop();
    manager->shutdown();
    status.emit({
        {"stage", "ipc_worker_stopped"},
        {"protocol", "RDSM"},
        {"pid", current_pid()},
    });
    return 0;
}

} // namespace readysteam::host
