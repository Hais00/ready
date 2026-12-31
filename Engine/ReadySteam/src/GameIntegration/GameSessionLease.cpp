// SPDX-License-Identifier: GPL-3.0-only
#include "GameIntegration/GameSessionLease.hpp"

#include "Core/ErrorMapping.hpp"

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
#  include <sys/file.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace readysteam::game_integration {

namespace {

bool is_transient_eresult(uint32_t eresult) noexcept {
    switch (static_cast<core::EResult>(eresult)) {
        case core::EResult::OK:
        case core::EResult::NoConnection:
        case core::EResult::Timeout:
        case core::EResult::ServiceUnavailable:
        case core::EResult::ConnectFailed:
        case core::EResult::IOFailure:
        case core::EResult::TryAnotherCM:
            return true;
        default:
            return false;
    }
}

#if defined(_WIN32)
std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring w(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), needed);
    return w;
}
#endif

} // namespace

void ConnectionLifetimeStateMachine::on_disconnected(std::optional<uint32_t> eresult) noexcept {
    disconnect_result_ = eresult;
    if (parked_ && (!eresult.has_value() ||
                    *eresult == 0 ||
                    *eresult == static_cast<uint32_t>(core::EResult::OK) ||
                    *eresult == static_cast<uint32_t>(core::EResult::NoConnection))) {
        return;
    }
    if (allow_park_ && eresult.has_value() &&
        *eresult == static_cast<uint32_t>(core::EResult::LoggedInElsewhere)) {
        authenticated_ = false;
        parked_ = true;
        disconnected_at_ms_.reset();
        return;
    }
    if (eresult.has_value() && !is_transient_eresult(*eresult)) {
        authenticated_ = false;
        stop_reason_code_ = kStopServerRejected;
    }
}

void ConnectionLifetimeStateMachine::park() noexcept {
    authenticated_ = false;
    parked_ = true;
    disconnected_at_ms_.reset();
}

void ConnectionLifetimeStateMachine::sample(
    int64_t elapsed_ms,
    bool logged_on,
    bool identity_matches,
    bool identity_guards) noexcept {
    if (stop_reason_code_ != kStopNone || parked_) {
        return;
    }
    if (logged_on) {
        if (!identity_guards || !identity_matches) {
            authenticated_ = false;
            stop_reason_code_ = !identity_guards ? kStopIdentityGuardsFailed : kStopIdentityMismatch;
            return;
        }
        authenticated_ = true;
        disconnected_at_ms_.reset();
        return;
    }

    authenticated_ = false;
    if (!disconnected_at_ms_.has_value()) {
        disconnected_at_ms_ = elapsed_ms;
    }
    if (elapsed_ms - *disconnected_at_ms_ >= kReconnectBudgetMs) {
        stop_reason_code_ = kStopReconnectBudgetExhausted;
    }
}

bool ConnectionLifetimeStateMachine::request_activation(int64_t elapsed_ms) noexcept {
    if (!parked_ || stop_reason_code_ != kStopNone) {
        return false;
    }
    parked_ = false;
    disconnected_at_ms_ = elapsed_ms;
    return true;
}

ServiceLeaseLock::~ServiceLeaseLock() {
    release();
}

ServiceLeaseLock::ServiceLeaseLock(ServiceLeaseLock&& other) noexcept
    : path_(std::move(other.path_)),
      held_(other.held_),
      owns_descriptor_(other.owns_descriptor_)
#if !defined(_WIN32)
      , fd_(other.fd_)
#else
      , handle_(other.handle_)
#endif
{
    other.held_ = false;
    other.owns_descriptor_ = false;
#if !defined(_WIN32)
    other.fd_ = -1;
#else
    other.handle_ = nullptr;
#endif
}

ServiceLeaseLock& ServiceLeaseLock::operator=(ServiceLeaseLock&& other) noexcept {
    if (this != &other) {
        release();
        path_ = std::move(other.path_);
        held_ = other.held_;
        owns_descriptor_ = other.owns_descriptor_;
#if !defined(_WIN32)
        fd_ = other.fd_;
        other.fd_ = -1;
#else
        handle_ = other.handle_;
        other.handle_ = nullptr;
#endif
        other.held_ = false;
        other.owns_descriptor_ = false;
    }
    return *this;
}

bool ServiceLeaseLock::acquire_path(std::string_view lease_file_path) noexcept {
    release();
    if (lease_file_path.empty()) {
        return false;
    }
#if !defined(_WIN32)
    std::string p(lease_file_path);
    const int fd = ::open(p.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::getuid()) {
        ::close(fd);
        return false;
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return false;
    }
    path_ = std::move(p);
    fd_ = fd;
    held_ = true;
    owns_descriptor_ = true;
    return true;
#else
    const std::wstring wp = utf8_to_wide(lease_file_path);
    if (wp.empty()) {
        return false;
    }
    HANDLE h = CreateFileW(
        wp.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        CloseHandle(h);
        return false;
    }
    OVERLAPPED ov{};
    if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov)) {
        CloseHandle(h);
        return false;
    }
    path_ = std::string(lease_file_path);
    handle_ = h;
    held_ = true;
    owns_descriptor_ = true;
    return true;
#endif
}

#if !defined(_WIN32)
bool ServiceLeaseLock::adopt_and_lock_fd(int fd) noexcept {
    release();
    if (fd < 5) {
        return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::getuid()) {
        return false;
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        return false;
    }
    const int fd_flags = ::fcntl(fd, F_GETFD);
    if (fd_flags >= 0) {
        (void)::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
    }
    fd_ = fd;
    held_ = true;
    owns_descriptor_ = false;
    return true;
}
#endif

void ServiceLeaseLock::release() noexcept {
    if (!held_) {
        return;
    }
#if !defined(_WIN32)
    if (fd_ >= 0) {
        (void)::flock(fd_, LOCK_UN);
        if (owns_descriptor_) {
            ::close(fd_);
        }
        fd_ = -1;
    }
#else
    HANDLE h = static_cast<HANDLE>(handle_);
    if (h != nullptr && h != INVALID_HANDLE_VALUE) {
        OVERLAPPED ov{};
        UnlockFileEx(h, 0, 1, 0, &ov);
        if (owns_descriptor_) {
            CloseHandle(h);
        }
        handle_ = nullptr;
    }
#endif
    held_ = false;
    owns_descriptor_ = false;
    path_.clear();
}

} // namespace readysteam::game_integration
