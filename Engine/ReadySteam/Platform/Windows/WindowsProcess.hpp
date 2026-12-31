// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Crypto.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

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

class WindowsJobObject final {
public:
#ifdef _WIN32
    using Handle = HANDLE;
    static inline constexpr Handle kInvalidHandle = nullptr;
#else
    using Handle = void*;
    static inline constexpr Handle kInvalidHandle = nullptr;
#endif

    WindowsJobObject() = default;
    ~WindowsJobObject();

    WindowsJobObject(const WindowsJobObject&) = delete;
    WindowsJobObject& operator=(const WindowsJobObject&) = delete;
    WindowsJobObject(WindowsJobObject&& other) noexcept;
    WindowsJobObject& operator=(WindowsJobObject&& other) noexcept;

    // Creates a Windows Job Object configured with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE.
    bool create_kill_on_close() noexcept;

    // Assigns a child process handle to this Job Object.
    bool assign_process(Handle process_handle) const noexcept;

    void close() noexcept;
    bool is_valid() const noexcept { return job_ != kInvalidHandle; }
    Handle native_handle() const noexcept { return job_; }

private:
    Handle job_{kInvalidHandle};
};

// RDYAUTH1 bootstrap handoff payload passed via inherited pipe / secure environment
// between ReadySteamHost.exe and a launched Windows game / helper process.
struct RdyAuth1Payload {
    static constexpr std::string_view kMagicPrefix = "RDYAUTH1:";

    uint32_t app_id{0};
    uint64_t steam_id{0};
    std::string pipe_name;
    core::SecretBuffer session_secret;

    bool is_valid() const noexcept;
    void clear() noexcept;

    // Serializes to "RDYAUTH1:<base64url/base64-json-or-binary>" into SecretBuffer.
    bool encode(core::SecretBuffer& out_encoded) const;
    static bool decode(std::string_view encoded, RdyAuth1Payload& out_payload);
};

class WindowsProcess final {
public:
#ifdef _WIN32
    using Handle = HANDLE;
#else
    using Handle = void*;
#endif

    // Marks specific handles inheritable and prepares an attribute list buffer
    // suitable for STARTUPINFOEXW (PROC_THREAD_ATTRIBUTE_HANDLE_LIST).
    static bool prepare_inherited_handle_list(
        std::span<const Handle> handles,
        std::vector<Handle>& out_validated_handles) noexcept;
};

} // namespace readysteam::platform::windows
