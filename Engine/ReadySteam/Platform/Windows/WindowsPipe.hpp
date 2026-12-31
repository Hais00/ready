// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace readysteam::platform::windows {

class WindowsPipe final {
public:
#ifdef _WIN32
    using Handle = HANDLE;
    // Win32 expresses this sentinel as an integer-to-pointer conversion,
    // which is not a constant expression in portable C++20.
    static inline Handle const kInvalidHandle = INVALID_HANDLE_VALUE;
#else
    using Handle = void*;
    static inline constexpr Handle kInvalidHandle = nullptr;
#endif

    struct AnonymousPipePair {
        Handle read_handle{kInvalidHandle};
        Handle write_handle{kInvalidHandle};
    };

    // Generates a pipe path matching \\.\pipe\ReadySteam-<namespace>-<hex_nonce>.
    static std::string make_pipe_name(const std::string& pipe_namespace, const std::string& nonce = {});

    // Creates a NamedPipe server instance with FILE_FLAG_OVERLAPPED and a DACL
    // restricted solely to the current process token user SID.
    static Handle create_server_pipe(
        const std::string& pipe_name,
        uint32_t buffer_size = 65536,
        bool first_instance = true) noexcept;

    // Waits for a client to connect to a server NamedPipe (bounded by timeout).
    static bool wait_for_client(Handle pipe_handle, std::chrono::milliseconds timeout) noexcept;

    // Connects a client to an existing NamedPipe with FILE_FLAG_OVERLAPPED.
    static Handle connect_client_pipe(
        const std::string& pipe_name,
        std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) noexcept;

    // Creates an anonymous pipe pair where either read or write end is marked inheritable
    // (and the opposite end explicitly has HANDLE_FLAG_INHERIT cleared).
    static bool create_inheritable_anonymous_pipe(
        AnonymousPipePair& out_pair,
        bool inherit_read_end,
        bool inherit_write_end,
        uint32_t buffer_size = 65536) noexcept;

    // Bounded overlapped / synchronous read of up to dst.size() bytes.
    // Returns false on EOF, error, or timeout (check out_eof / out_timed_out).
    static bool read_bounded(
        Handle handle,
        std::span<uint8_t> dst,
        size_t& out_bytes_read,
        std::chrono::milliseconds timeout,
        bool& out_eof,
        bool& out_timed_out) noexcept;

    // Bounded overlapped / synchronous write of all bytes in src.
    static bool write_all_bounded(
        Handle handle,
        std::span<const uint8_t> src,
        std::chrono::milliseconds timeout) noexcept;

    static void close_handle(Handle& handle) noexcept;
};

} // namespace readysteam::platform::windows
