// SPDX-License-Identifier: GPL-3.0-only
#include "GameIntegration/RdyAuth1.hpp"

#include "Core/StringUtils.hpp"

#include <openssl/crypto.h>

#include <algorithm>
#include <array>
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
#  include <atomic>
#  include <chrono>
#  include <condition_variable>
#  include <mutex>
#  include <thread>
#else
#  include <cerrno>
#  include <fcntl.h>
#  include <poll.h>
#  include <sys/stat.h>
#  include <time.h>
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

uint64_t read_u64_be(const uint8_t* p) noexcept {
    return (static_cast<uint64_t>(read_u32_be(p)) << 32) |
           static_cast<uint64_t>(read_u32_be(p + 4));
}

void write_u32_be(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

void write_u64_be(uint8_t* p, uint64_t v) noexcept {
    write_u32_be(p, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFu));
    write_u32_be(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

bool all_zero(const std::vector<uint8_t>& buf) noexcept {
    for (uint8_t b : buf) {
        if (b != 0) {
            return false;
        }
    }
    return true;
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
        errno = ETIMEDOUT;
        return -1;
    }
    const int64_t ms = (ns + 999999LL) / 1000000LL;
    return ms > std::numeric_limits<int>::max() ? std::numeric_limits<int>::max() : static_cast<int>(ms);
}

RdyAuth1Status wait_fd_readable(int fd, const struct timespec& deadline) noexcept {
    for (;;) {
        const int timeout = remaining_ms(deadline);
        if (timeout < 0) {
            return RdyAuth1Status::Timeout;
        }
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        const int rc = ::poll(&pfd, 1, timeout);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return RdyAuth1Status::IoError;
        }
        if (rc == 0 || remaining_ms(deadline) < 0) {
            return RdyAuth1Status::Timeout;
        }
        if ((pfd.revents & POLLNVAL) != 0) {
            return RdyAuth1Status::IoError;
        }
        if ((pfd.revents & (POLLIN | POLLHUP)) != 0) {
            return RdyAuth1Status::Ok;
        }
        return RdyAuth1Status::IoError;
    }
}

RdyAuth1Status read_exact_fd(int fd, uint8_t* dst, size_t len, const struct timespec& deadline) noexcept {
    size_t offset = 0;
    while (offset < len) {
        const RdyAuth1Status wait_st = wait_fd_readable(fd, deadline);
        if (wait_st != RdyAuth1Status::Ok) {
            return wait_st;
        }
        const ssize_t n = ::read(fd, dst + offset, len - offset);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return RdyAuth1Status::IoError;
        }
        if (n == 0) {
            return RdyAuth1Status::InvalidFrame; // Early EOF
        }
        offset += static_cast<size_t>(n);
    }
    return RdyAuth1Status::Ok;
}

RdyAuth1Status expect_eof_fd(int fd, const struct timespec& deadline) noexcept {
    for (;;) {
        const RdyAuth1Status wait_st = wait_fd_readable(fd, deadline);
        if (wait_st != RdyAuth1Status::Ok) {
            return wait_st;
        }
        uint8_t extra = 0;
        const ssize_t n = ::read(fd, &extra, 1);
        OPENSSL_cleanse(&extra, sizeof(extra));
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return RdyAuth1Status::IoError;
        }
        if (n > 0) {
            return RdyAuth1Status::InvalidFrame;
        }
        return RdyAuth1Status::Ok;
    }
}
#endif

} // namespace

RdyAuth1Credential::~RdyAuth1Credential() {
    clear();
}

RdyAuth1Credential::RdyAuth1Credential(RdyAuth1Credential&& other) noexcept
    : steam_id_(other.steam_id_),
      app_id_(other.app_id_),
      account_len_(other.account_len_),
      token_len_(other.token_len_),
      secrets_cleared_(other.secrets_cleared_),
      account_buf_(std::move(other.account_buf_)),
      token_buf_(std::move(other.token_buf_)) {
    other.steam_id_ = 0;
    other.app_id_ = 0;
    other.account_len_ = 0;
    other.token_len_ = 0;
    other.secrets_cleared_ = true;
}

RdyAuth1Credential& RdyAuth1Credential::operator=(RdyAuth1Credential&& other) noexcept {
    if (this != &other) {
        clear();
        steam_id_ = other.steam_id_;
        app_id_ = other.app_id_;
        account_len_ = other.account_len_;
        token_len_ = other.token_len_;
        secrets_cleared_ = other.secrets_cleared_;
        account_buf_ = std::move(other.account_buf_);
        token_buf_ = std::move(other.token_buf_);
        other.steam_id_ = 0;
        other.app_id_ = 0;
        other.account_len_ = 0;
        other.token_len_ = 0;
        other.secrets_cleared_ = true;
    }
    return *this;
}

const char* RdyAuth1Credential::account_c_str() const noexcept {
    if (secrets_cleared_ || account_buf_.empty()) {
        return "";
    }
    return reinterpret_cast<const char*>(account_buf_.data());
}

std::string_view RdyAuth1Credential::account_view() const noexcept {
    if (secrets_cleared_ || account_len_ == 0 || account_buf_.size() <= account_len_) {
        return {};
    }
    return {reinterpret_cast<const char*>(account_buf_.data()), account_len_};
}

const char* RdyAuth1Credential::token_c_str() const noexcept {
    if (secrets_cleared_ || token_buf_.empty()) {
        return "";
    }
    return reinterpret_cast<const char*>(token_buf_.data());
}

std::string_view RdyAuth1Credential::token_view() const noexcept {
    if (secrets_cleared_ || token_len_ == 0 || token_buf_.size() <= token_len_) {
        return {};
    }
    return {reinterpret_cast<const char*>(token_buf_.data()), token_len_};
}

const uint8_t* RdyAuth1Credential::account_data() const noexcept {
    return account_buf_.empty() ? nullptr : account_buf_.data();
}

const uint8_t* RdyAuth1Credential::token_data() const noexcept {
    return token_buf_.empty() ? nullptr : token_buf_.data();
}

void RdyAuth1Credential::clear_secrets() noexcept {
    if (!account_buf_.empty()) {
        OPENSSL_cleanse(account_buf_.data(), account_buf_.size());
    }
    if (!token_buf_.empty()) {
        OPENSSL_cleanse(token_buf_.data(), token_buf_.size());
    }
    account_len_ = 0;
    token_len_ = 0;
    secrets_cleared_ = true;
}

void RdyAuth1Credential::clear() noexcept {
    clear_secrets();
    account_buf_.clear();
    token_buf_.clear();
    steam_id_ = 0;
    app_id_ = 0;
}

bool RdyAuth1Credential::owned_buffers_cleared() const noexcept {
    return secrets_cleared_ && all_zero(account_buf_) && all_zero(token_buf_);
}

bool RdyAuth1Frame::is_valid_steam_id(uint64_t steam_id) noexcept {
    return core::is_valid_individual_steam_id(steam_id);
}

bool RdyAuth1Frame::is_valid_account(std::string_view account) noexcept {
    if (account.size() < kMinAccountBytes || account.size() > kMaxAccountBytes) {
        return false;
    }
    for (unsigned char ch : account) {
        const bool ok =
            (ch >= 'a' && ch <= 'z') ||
            (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') ||
            ch == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool RdyAuth1Frame::is_valid_token(std::string_view token) noexcept {
    if (token.size() < kMinTokenBytes || token.size() > kMaxTokenBytes) {
        return false;
    }
    for (unsigned char ch : token) {
        if (ch < 33 || ch > 126) {
            return false;
        }
    }
    return true;
}

void RdyAuth1Frame::cleanse_memory(void* ptr, size_t size) noexcept {
    if (ptr != nullptr && size > 0) {
        OPENSSL_cleanse(ptr, size);
    }
}

bool RdyAuth1Frame::encode(
    std::string_view account,
    std::string_view token,
    uint64_t steam_id,
    uint32_t app_id,
    std::vector<uint8_t>& out_wire) {
    if (!out_wire.empty()) {
        OPENSSL_cleanse(out_wire.data(), out_wire.size());
        out_wire.clear();
    }
    if (!is_valid_account(account) ||
        !is_valid_token(token) ||
        !is_valid_steam_id(steam_id) ||
        app_id == 0 ||
        app_id == std::numeric_limits<uint32_t>::max()) {
        return false;
    }

    out_wire.resize(kHeaderBytes + account.size() + token.size());
    std::memcpy(out_wire.data(), kMagic.data(), kMagic.size());
    write_u32_be(out_wire.data() + 8, static_cast<uint32_t>(account.size()));
    write_u32_be(out_wire.data() + 12, static_cast<uint32_t>(token.size()));
    write_u64_be(out_wire.data() + 16, steam_id);
    write_u32_be(out_wire.data() + 24, app_id);
    std::memcpy(out_wire.data() + kHeaderBytes, account.data(), account.size());
    std::memcpy(out_wire.data() + kHeaderBytes + account.size(), token.data(), token.size());
    return true;
}

RdyAuth1Status RdyAuth1Frame::decode(
    std::span<const uint8_t> wire,
    RdyAuth1Credential& out_credential) noexcept {
    out_credential.clear();

    if (wire.size() < kMinFrameBytes || wire.size() > kMaxFrameBytes) {
        return RdyAuth1Status::InvalidFrame;
    }
    if (std::memcmp(wire.data(), kMagic.data(), kMagic.size()) != 0) {
        return RdyAuth1Status::InvalidFrame;
    }

    const uint32_t account_len = read_u32_be(wire.data() + 8);
    const uint32_t token_len = read_u32_be(wire.data() + 12);
    const uint64_t steam_id = read_u64_be(wire.data() + 16);
    const uint32_t app_id = read_u32_be(wire.data() + 24);

    if (account_len < kMinAccountBytes || account_len > kMaxAccountBytes ||
        token_len < kMinTokenBytes || token_len > kMaxTokenBytes ||
        app_id == 0 || app_id == std::numeric_limits<uint32_t>::max() ||
        !is_valid_steam_id(steam_id)) {
        return RdyAuth1Status::InvalidFrame;
    }

    const size_t expected_total = kHeaderBytes + static_cast<size_t>(account_len) + static_cast<size_t>(token_len);
    if (wire.size() != expected_total) {
        return RdyAuth1Status::InvalidFrame;
    }

    const std::string_view account_sv(
        reinterpret_cast<const char*>(wire.data() + kHeaderBytes),
        account_len);
    const std::string_view token_sv(
        reinterpret_cast<const char*>(wire.data() + kHeaderBytes + account_len),
        token_len);

    if (!is_valid_account(account_sv) || !is_valid_token(token_sv)) {
        return RdyAuth1Status::InvalidFrame;
    }

    try {
        // Extra trailing NUL byte is owned locally for native C APIs, never from wire.
        std::vector<uint8_t> account_buf(static_cast<size_t>(account_len) + 1, 0);
        std::vector<uint8_t> token_buf(static_cast<size_t>(token_len) + 1, 0);
        std::memcpy(account_buf.data(), account_sv.data(), account_len);
        std::memcpy(token_buf.data(), token_sv.data(), token_len);

        out_credential.steam_id_ = steam_id;
        out_credential.app_id_ = app_id;
        out_credential.account_len_ = account_len;
        out_credential.token_len_ = token_len;
        out_credential.account_buf_ = std::move(account_buf);
        out_credential.token_buf_ = std::move(token_buf);
        out_credential.secrets_cleared_ = false;
        return RdyAuth1Status::Ok;
    } catch (...) {
        out_credential.clear();
        return RdyAuth1Status::IoError;
    }
}

#if !defined(_WIN32)
RdyAuth1Status RdyAuth1Frame::read_from_fd(
    int fd,
    RdyAuth1Credential& out_credential,
    uint32_t timeout_ms,
    bool require_fifo) noexcept {
    out_credential.clear();
    if (fd < 0) {
        return RdyAuth1Status::PipeRequired;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        return RdyAuth1Status::IoError;
    }
    if (require_fifo && !S_ISFIFO(st.st_mode)) {
        return RdyAuth1Status::PipeRequired;
    }

    const int orig_flags = ::fcntl(fd, F_GETFL);
    if (orig_flags < 0) {
        return RdyAuth1Status::IoError;
    }
    if ((orig_flags & O_ACCMODE) == O_WRONLY) {
        return RdyAuth1Status::PipeRequired;
    }

    bool restore_flags = false;
    if ((orig_flags & O_NONBLOCK) == 0) {
        if (::fcntl(fd, F_SETFL, orig_flags | O_NONBLOCK) != 0) {
            return RdyAuth1Status::IoError;
        }
        restore_flags = true;
    }

    struct FlagRestorer {
        int fd;
        int flags;
        bool active;
        ~FlagRestorer() {
            if (active) {
                (void)::fcntl(fd, F_SETFL, flags);
            }
        }
    } restorer{fd, orig_flags, restore_flags};

    struct timespec deadline{};
    if (::clock_gettime(CLOCK_MONOTONIC, &deadline) != 0) {
        return RdyAuth1Status::IoError;
    }
    deadline.tv_sec += static_cast<time_t>(timeout_ms / 1000u);
    deadline.tv_nsec += static_cast<long>(timeout_ms % 1000u) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }

    std::array<uint8_t, kHeaderBytes> header{};
    auto cleanse_header = [&]() {
        OPENSSL_cleanse(header.data(), header.size());
    };

    RdyAuth1Status st_read = read_exact_fd(fd, header.data(), header.size(), deadline);
    if (st_read != RdyAuth1Status::Ok) {
        cleanse_header();
        return st_read;
    }

    if (std::memcmp(header.data(), kMagic.data(), kMagic.size()) != 0) {
        cleanse_header();
        return RdyAuth1Status::InvalidFrame;
    }

    const uint32_t account_len = read_u32_be(header.data() + 8);
    const uint32_t token_len = read_u32_be(header.data() + 12);
    const uint64_t steam_id = read_u64_be(header.data() + 16);
    const uint32_t app_id = read_u32_be(header.data() + 24);
    cleanse_header();

    if (account_len < kMinAccountBytes || account_len > kMaxAccountBytes ||
        token_len < kMinTokenBytes || token_len > kMaxTokenBytes ||
        app_id == 0 || app_id == std::numeric_limits<uint32_t>::max() ||
        !is_valid_steam_id(steam_id)) {
        return RdyAuth1Status::InvalidFrame;
    }

    std::vector<uint8_t> account_buf;
    std::vector<uint8_t> token_buf;
    try {
        account_buf.assign(static_cast<size_t>(account_len) + 1, 0);
        token_buf.assign(static_cast<size_t>(token_len) + 1, 0);
    } catch (...) {
        return RdyAuth1Status::IoError;
    }

    auto cleanse_locals = [&]() {
        if (!account_buf.empty()) {
            OPENSSL_cleanse(account_buf.data(), account_buf.size());
        }
        if (!token_buf.empty()) {
            OPENSSL_cleanse(token_buf.data(), token_buf.size());
        }
    };

    st_read = read_exact_fd(fd, account_buf.data(), account_len, deadline);
    if (st_read != RdyAuth1Status::Ok) {
        cleanse_locals();
        return st_read;
    }

    st_read = read_exact_fd(fd, token_buf.data(), token_len, deadline);
    if (st_read != RdyAuth1Status::Ok) {
        cleanse_locals();
        return st_read;
    }

    const std::string_view account_sv(reinterpret_cast<const char*>(account_buf.data()), account_len);
    const std::string_view token_sv(reinterpret_cast<const char*>(token_buf.data()), token_len);
    if (!is_valid_account(account_sv) || !is_valid_token(token_sv)) {
        cleanse_locals();
        return RdyAuth1Status::InvalidFrame;
    }

    const RdyAuth1Status eof_st = expect_eof_fd(fd, deadline);
    if (eof_st != RdyAuth1Status::Ok) {
        cleanse_locals();
        return eof_st;
    }

    out_credential.steam_id_ = steam_id;
    out_credential.app_id_ = app_id;
    out_credential.account_len_ = account_len;
    out_credential.token_len_ = token_len;
    out_credential.account_buf_ = std::move(account_buf);
    out_credential.token_buf_ = std::move(token_buf);
    out_credential.secrets_cleared_ = false;
    return RdyAuth1Status::Ok;
}
#endif

RdyAuth1Status RdyAuth1Frame::read_from_stdin(
    RdyAuth1Credential& out_credential,
    uint32_t timeout_ms) noexcept {
#if !defined(_WIN32)
    return read_from_fd(STDIN_FILENO, out_credential, timeout_ms, true);
#else
    out_credential.clear();
    HANDLE stdin_handle = GetStdHandle(STD_INPUT_HANDLE);
    if (stdin_handle == nullptr || stdin_handle == INVALID_HANDLE_VALUE ||
        GetFileType(stdin_handle) != FILE_TYPE_PIPE) {
        return RdyAuth1Status::PipeRequired;
    }

    struct SharedReadState {
        std::mutex mtx;
        std::condition_variable cv;
        bool done{false};
        RdyAuth1Status status{RdyAuth1Status::Timeout};
        RdyAuth1Credential cred;
    };
    auto shared = std::make_shared<SharedReadState>();

    std::thread reader([stdin_handle, shared]() {
        auto read_exact = [&](uint8_t* dst, size_t len) -> RdyAuth1Status {
            size_t off = 0;
            while (off < len) {
                DWORD got = 0;
                const DWORD chunk = static_cast<DWORD>(len - off);
                if (!ReadFile(stdin_handle, dst + off, chunk, &got, nullptr)) {
                    const DWORD err = GetLastError();
                    if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF) {
                        return RdyAuth1Status::InvalidFrame;
                    }
                    return RdyAuth1Status::IoError;
                }
                if (got == 0) {
                    return RdyAuth1Status::InvalidFrame;
                }
                off += static_cast<size_t>(got);
            }
            return RdyAuth1Status::Ok;
        };

        std::array<uint8_t, kHeaderBytes> header{};
        auto finish = [&](RdyAuth1Status st) {
            OPENSSL_cleanse(header.data(), header.size());
            std::lock_guard<std::mutex> lock(shared->mtx);
            shared->status = st;
            shared->done = true;
            shared->cv.notify_all();
        };

        RdyAuth1Status st = read_exact(header.data(), header.size());
        if (st != RdyAuth1Status::Ok) {
            finish(st);
            return;
        }
        if (std::memcmp(header.data(), kMagic.data(), kMagic.size()) != 0) {
            finish(RdyAuth1Status::InvalidFrame);
            return;
        }
        const uint32_t account_len = read_u32_be(header.data() + 8);
        const uint32_t token_len = read_u32_be(header.data() + 12);
        const uint64_t steam_id = read_u64_be(header.data() + 16);
        const uint32_t app_id = read_u32_be(header.data() + 24);
        OPENSSL_cleanse(header.data(), header.size());

        if (account_len < kMinAccountBytes || account_len > kMaxAccountBytes ||
            token_len < kMinTokenBytes || token_len > kMaxTokenBytes ||
            app_id == 0 || app_id == std::numeric_limits<uint32_t>::max() ||
            !is_valid_steam_id(steam_id)) {
            finish(RdyAuth1Status::InvalidFrame);
            return;
        }

        std::vector<uint8_t> account_buf(static_cast<size_t>(account_len) + 1, 0);
        std::vector<uint8_t> token_buf(static_cast<size_t>(token_len) + 1, 0);
        auto cleanse_bufs = [&]() {
            if (!account_buf.empty()) OPENSSL_cleanse(account_buf.data(), account_buf.size());
            if (!token_buf.empty()) OPENSSL_cleanse(token_buf.data(), token_buf.size());
        };

        st = read_exact(account_buf.data(), account_len);
        if (st != RdyAuth1Status::Ok) {
            cleanse_bufs();
            finish(st);
            return;
        }
        st = read_exact(token_buf.data(), token_len);
        if (st != RdyAuth1Status::Ok) {
            cleanse_bufs();
            finish(st);
            return;
        }

        const std::string_view account_sv(reinterpret_cast<const char*>(account_buf.data()), account_len);
        const std::string_view token_sv(reinterpret_cast<const char*>(token_buf.data()), token_len);
        if (!is_valid_account(account_sv) || !is_valid_token(token_sv)) {
            cleanse_bufs();
            finish(RdyAuth1Status::InvalidFrame);
            return;
        }

        uint8_t extra = 0;
        DWORD extra_read = 0;
        if (ReadFile(stdin_handle, &extra, 1, &extra_read, nullptr)) {
            OPENSSL_cleanse(&extra, sizeof(extra));
            if (extra_read != 0) {
                cleanse_bufs();
                finish(RdyAuth1Status::InvalidFrame);
                return;
            }
        } else {
            const DWORD err = GetLastError();
            if (err != ERROR_BROKEN_PIPE && err != ERROR_HANDLE_EOF) {
                cleanse_bufs();
                finish(RdyAuth1Status::IoError);
                return;
            }
        }

        {
            std::lock_guard<std::mutex> lock(shared->mtx);
            shared->cred.steam_id_ = steam_id;
            shared->cred.app_id_ = app_id;
            shared->cred.account_len_ = account_len;
            shared->cred.token_len_ = token_len;
            shared->cred.account_buf_ = std::move(account_buf);
            shared->cred.token_buf_ = std::move(token_buf);
            shared->cred.secrets_cleared_ = false;
            shared->status = RdyAuth1Status::Ok;
            shared->done = true;
            shared->cv.notify_all();
        }
    });

    std::unique_lock<std::mutex> lock(shared->mtx);
    const bool completed = shared->cv.wait_for(
        lock,
        std::chrono::milliseconds(timeout_ms),
        [&]() { return shared->done; });
    if (!completed) {
        lock.unlock();
        CancelSynchronousIo(reader.native_handle());
        reader.detach();
        return RdyAuth1Status::Timeout;
    }

    const RdyAuth1Status result = shared->status;
    if (result == RdyAuth1Status::Ok) {
        out_credential = std::move(shared->cred);
    }
    lock.unlock();
    reader.join();
    return result;
#endif
}

} // namespace readysteam::game_integration
