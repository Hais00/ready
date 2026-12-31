// SPDX-License-Identifier: GPL-3.0-only
#include "Windows/WindowsPipe.hpp"

#include "Core/Crypto.hpp"
#include "Core/StringUtils.hpp"

#ifdef _WIN32
#  include <aclapi.h>
#  include <sddl.h>
#endif

#include <algorithm>
#include <array>
#include <limits>
#include <vector>

namespace readysteam::platform::windows {

#ifdef _WIN32
namespace {

std::wstring utf8_to_wide(const std::string& utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8,
        MB_ERR_INVALID_CHARS,
        utf8.data(),
        static_cast<int>(utf8.size()),
        nullptr,
        0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            utf8.data(),
            static_cast<int>(utf8.size()),
            wide.data(),
            needed) != needed) {
        return {};
    }
    return wide;
}

struct LocalFreeDeleter {
    void operator()(void* p) const noexcept {
        if (p) LocalFree(p);
    }
};

struct HandleCloser {
    void operator()(HANDLE h) const noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }
};

using ScopedHandle = std::unique_ptr<void, HandleCloser>;
using ScopedAcl = std::unique_ptr<ACL, LocalFreeDeleter>;

bool build_current_user_dacl(
    std::vector<uint8_t>& out_token_user_buf,
    SECURITY_DESCRIPTOR& out_sd,
    ScopedAcl& out_acl) noexcept {
    HANDLE raw_token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) {
        return false;
    }
    ScopedHandle token(raw_token);

    DWORD needed = 0;
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &needed);
    if (needed == 0 || GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        return false;
    }

    out_token_user_buf.resize(needed);
    if (!GetTokenInformation(
            token.get(),
            TokenUser,
            out_token_user_buf.data(),
            needed,
            &needed)) {
        return false;
    }

    auto* token_user = reinterpret_cast<TOKEN_USER*>(out_token_user_buf.data());
    if (!token_user->User.Sid) {
        return false;
    }

    EXPLICIT_ACCESS_W ea{};
    ea.grfAccessPermissions = GENERIC_ALL;
    ea.grfAccessMode = SET_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(token_user->User.Sid);

    PACL raw_acl = nullptr;
    if (SetEntriesInAclW(1, &ea, nullptr, &raw_acl) != ERROR_SUCCESS || !raw_acl) {
        return false;
    }
    out_acl.reset(raw_acl);

    if (!InitializeSecurityDescriptor(&out_sd, SECURITY_DESCRIPTOR_REVISION)) {
        return false;
    }
    if (!SetSecurityDescriptorOwner(&out_sd, token_user->User.Sid, FALSE)) {
        return false;
    }
    if (!SetSecurityDescriptorDacl(&out_sd, TRUE, out_acl.get(), FALSE)) {
        return false;
    }
    return true;
}

std::string sanitize_pipe_component(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (unsigned char ch : input) {
        if ((ch >= 'a' && ch <= 'z') ||
            (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') ||
            ch == '-' || ch == '_') {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('_');
        }
    }
    if (out.empty()) {
        out = "default";
    }
    if (out.size() > 64) {
        out.resize(64);
    }
    return out;
}

} // namespace
#endif // _WIN32

std::string WindowsPipe::make_pipe_name(const std::string& pipe_namespace, const std::string& nonce) {
    std::string clean_ns;
    clean_ns.reserve(pipe_namespace.size());
    for (unsigned char ch : pipe_namespace) {
        if ((ch >= 'a' && ch <= 'z') ||
            (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') ||
            ch == '-' || ch == '_') {
            clean_ns.push_back(static_cast<char>(ch));
        } else {
            clean_ns.push_back('_');
        }
    }
    if (clean_ns.empty()) {
        clean_ns = "ipc";
    }
    if (clean_ns.size() > 48) {
        clean_ns.resize(48);
    }

    std::string clean_nonce;
    if (!nonce.empty()) {
        for (unsigned char ch : nonce) {
            if ((ch >= 'a' && ch <= 'z') ||
                (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9') ||
                ch == '-' || ch == '_') {
                clean_nonce.push_back(static_cast<char>(ch));
            }
        }
    }
    if (clean_nonce.empty()) {
        std::array<uint8_t, 16> rnd{};
        if (core::random_bytes(rnd)) {
            clean_nonce = core::hex_encode(rnd);
        } else {
            clean_nonce = "0000000000000000";
        }
    }

    return std::string(R"(\\.\pipe\ReadySteam-)") + clean_ns + "-" + clean_nonce;
}

WindowsPipe::Handle WindowsPipe::create_server_pipe(
    const std::string& pipe_name,
    uint32_t buffer_size,
    bool first_instance) noexcept {
#ifdef _WIN32
    const std::wstring wide_name = utf8_to_wide(pipe_name);
    if (wide_name.empty()) {
        return kInvalidHandle;
    }

    std::vector<uint8_t> token_buf;
    SECURITY_DESCRIPTOR sd{};
    ScopedAcl acl;
    if (!build_current_user_dacl(token_buf, sd, acl)) {
        return kInvalidHandle;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = &sd;
    sa.bInheritHandle = FALSE;

    DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
    if (first_instance) {
        open_mode |= FILE_FLAG_FIRST_PIPE_INSTANCE;
    }

    const DWORD buf = std::max<DWORD>(4096u, buffer_size);
    HANDLE h = CreateNamedPipeW(
        wide_name.c_str(),
        open_mode,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES,
        buf,
        buf,
        0,
        &sa);
    return h;
#else
    (void)pipe_name;
    (void)buffer_size;
    (void)first_instance;
    return kInvalidHandle;
#endif
}

bool WindowsPipe::wait_for_client(Handle pipe_handle, std::chrono::milliseconds timeout) noexcept {
#ifdef _WIN32
    if (pipe_handle == nullptr || pipe_handle == INVALID_HANDLE_VALUE) {
        return false;
    }

    ScopedHandle evt(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!evt) {
        return false;
    }

    OVERLAPPED ov{};
    ov.hEvent = evt.get();

    if (ConnectNamedPipe(pipe_handle, &ov)) {
        return true;
    }
    const DWORD err = GetLastError();
    if (err == ERROR_PIPE_CONNECTED) {
        return true;
    }
    if (err != ERROR_IO_PENDING) {
        return false;
    }

    const DWORD wait_ms = timeout.count() < 0
        ? INFINITE
        : static_cast<DWORD>(std::min<long long>(timeout.count(), std::numeric_limits<DWORD>::max() - 1));
    const DWORD wait_res = WaitForSingleObject(evt.get(), wait_ms);
    if (wait_res != WAIT_OBJECT_0) {
        CancelIoEx(pipe_handle, &ov);
        DWORD ignored = 0;
        GetOverlappedResult(pipe_handle, &ov, &ignored, TRUE);
        return false;
    }

    DWORD transferred = 0;
    return GetOverlappedResult(pipe_handle, &ov, &transferred, FALSE) != FALSE;
#else
    (void)pipe_handle;
    (void)timeout;
    return false;
#endif
}

WindowsPipe::Handle WindowsPipe::connect_client_pipe(
    const std::string& pipe_name,
    std::chrono::milliseconds timeout) noexcept {
#ifdef _WIN32
    const std::wstring wide_name = utf8_to_wide(pipe_name);
    if (wide_name.empty()) {
        return kInvalidHandle;
    }

    const auto deadline = std::chrono::steady_clock::now() +
        (timeout.count() > 0 ? timeout : std::chrono::milliseconds(1000));

    while (true) {
        HANDLE h = CreateFileW(
            wide_name.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
            nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            return h;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_PIPE_BUSY) {
            return kInvalidHandle;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return kInvalidHandle;
        }
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        const DWORD wait_ms = static_cast<DWORD>(std::clamp<long long>(rem.count(), 1, 250));
        WaitNamedPipeW(wide_name.c_str(), wait_ms);
    }
#else
    (void)pipe_name;
    (void)timeout;
    return kInvalidHandle;
#endif
}

bool WindowsPipe::create_inheritable_anonymous_pipe(
    AnonymousPipePair& out_pair,
    bool inherit_read_end,
    bool inherit_write_end,
    uint32_t buffer_size) noexcept {
    out_pair.read_handle = kInvalidHandle;
    out_pair.write_handle = kInvalidHandle;
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = nullptr;
    sa.bInheritHandle = TRUE;

    HANDLE r = INVALID_HANDLE_VALUE;
    HANDLE w = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&r, &w, &sa, buffer_size)) {
        return false;
    }

    if (!inherit_read_end) {
        if (!SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0)) {
            CloseHandle(r);
            CloseHandle(w);
            return false;
        }
    }
    if (!inherit_write_end) {
        if (!SetHandleInformation(w, HANDLE_FLAG_INHERIT, 0)) {
            CloseHandle(r);
            CloseHandle(w);
            return false;
        }
    }

    out_pair.read_handle = r;
    out_pair.write_handle = w;
    return true;
#else
    (void)inherit_read_end;
    (void)inherit_write_end;
    (void)buffer_size;
    return false;
#endif
}

bool WindowsPipe::read_bounded(
    Handle handle,
    std::span<uint8_t> dst,
    size_t& out_bytes_read,
    std::chrono::milliseconds timeout,
    bool& out_eof,
    bool& out_timed_out) noexcept {
    out_bytes_read = 0;
    out_eof = false;
    out_timed_out = false;
#ifdef _WIN32
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    if (dst.empty()) {
        return true;
    }

    ScopedHandle evt(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!evt) {
        return false;
    }

    OVERLAPPED ov{};
    ov.hEvent = evt.get();

    const DWORD to_read = static_cast<DWORD>(
        std::min<size_t>(dst.size(), std::numeric_limits<DWORD>::max()));
    DWORD bytes_read = 0;
    if (ReadFile(handle, dst.data(), to_read, &bytes_read, &ov)) {
        if (bytes_read == 0) {
            out_eof = true;
            return false;
        }
        out_bytes_read = bytes_read;
        return true;
    }

    const DWORD err = GetLastError();
    if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF) {
        out_eof = true;
        return false;
    }
    if (err != ERROR_IO_PENDING) {
        return false;
    }

    const DWORD wait_ms = timeout.count() < 0
        ? INFINITE
        : static_cast<DWORD>(std::min<long long>(timeout.count(), std::numeric_limits<DWORD>::max() - 1));
    const DWORD wait_res = WaitForSingleObject(evt.get(), wait_ms);
    if (wait_res == WAIT_TIMEOUT) {
        CancelIoEx(handle, &ov);
        DWORD ignored = 0;
        GetOverlappedResult(handle, &ov, &ignored, TRUE);
        out_timed_out = true;
        return false;
    }
    if (wait_res != WAIT_OBJECT_0) {
        CancelIoEx(handle, &ov);
        DWORD ignored = 0;
        GetOverlappedResult(handle, &ov, &ignored, TRUE);
        return false;
    }

    if (!GetOverlappedResult(handle, &ov, &bytes_read, FALSE)) {
        const DWORD ov_err = GetLastError();
        if (ov_err == ERROR_BROKEN_PIPE || ov_err == ERROR_HANDLE_EOF) {
            out_eof = true;
        }
        return false;
    }
    if (bytes_read == 0) {
        out_eof = true;
        return false;
    }
    out_bytes_read = bytes_read;
    return true;
#else
    (void)handle;
    (void)dst;
    (void)timeout;
    return false;
#endif
}

bool WindowsPipe::write_all_bounded(
    Handle handle,
    std::span<const uint8_t> src,
    std::chrono::milliseconds timeout) noexcept {
#ifdef _WIN32
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    if (src.empty()) {
        return true;
    }

    ScopedHandle evt(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!evt) {
        return false;
    }

    const auto deadline = (timeout.count() < 0)
        ? std::chrono::steady_clock::time_point::max()
        : std::chrono::steady_clock::now() + timeout;

    size_t offset = 0;
    while (offset < src.size()) {
        ResetEvent(evt.get());
        OVERLAPPED ov{};
        ov.hEvent = evt.get();

        const DWORD chunk = static_cast<DWORD>(
            std::min<size_t>(src.size() - offset, std::numeric_limits<DWORD>::max()));
        DWORD written = 0;
        if (WriteFile(handle, src.data() + offset, chunk, &written, &ov)) {
            if (written == 0) {
                return false;
            }
            offset += written;
            continue;
        }

        const DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            return false;
        }

        DWORD wait_ms = INFINITE;
        if (deadline != std::chrono::steady_clock::time_point::max()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                CancelIoEx(handle, &ov);
                DWORD ignored = 0;
                GetOverlappedResult(handle, &ov, &ignored, TRUE);
                return false;
            }
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
            wait_ms = static_cast<DWORD>(std::max<long long>(1, rem.count()));
        }

        const DWORD wait_res = WaitForSingleObject(evt.get(), wait_ms);
        if (wait_res != WAIT_OBJECT_0) {
            CancelIoEx(handle, &ov);
            DWORD ignored = 0;
            GetOverlappedResult(handle, &ov, &ignored, TRUE);
            return false;
        }

        if (!GetOverlappedResult(handle, &ov, &written, FALSE) || written == 0) {
            return false;
        }
        offset += written;
    }
    return true;
#else
    (void)handle;
    (void)src;
    (void)timeout;
    return false;
#endif
}

void WindowsPipe::close_handle(Handle& handle) noexcept {
#ifdef _WIN32
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
        CloseHandle(handle);
        handle = INVALID_HANDLE_VALUE;
    }
#else
    handle = nullptr;
#endif
}

} // namespace readysteam::platform::windows
