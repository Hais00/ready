// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <ReadySteam/ReadySteamVersion.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace readysteam::game_integration {

enum class RdyAuth1Status : int32_t {
    Ok = 0,
    PipeRequired = 1,
    InvalidFrame = 2,
    Timeout = 3,
    IoError = 4,
};

// Owns only Ready's private mutable input buffers (NUL-terminated for native C calls).
// Never logs, copies into argv/env, or outlives pre-DLL credential zeroization.
class RS_API RdyAuth1Credential final {
public:
    RdyAuth1Credential() = default;
    ~RdyAuth1Credential();

    RdyAuth1Credential(const RdyAuth1Credential&) = delete;
    RdyAuth1Credential& operator=(const RdyAuth1Credential&) = delete;
    RdyAuth1Credential(RdyAuth1Credential&& other) noexcept;
    RdyAuth1Credential& operator=(RdyAuth1Credential&& other) noexcept;

    uint64_t steam_id() const noexcept { return steam_id_; }
    uint32_t app_id() const noexcept { return app_id_; }

    const char* account_c_str() const noexcept;
    std::string_view account_view() const noexcept;

    const char* token_c_str() const noexcept;
    std::string_view token_view() const noexcept;

    // Mutable NUL-terminated spans for passing directly to pinned C APIs before zeroization.
    const uint8_t* account_data() const noexcept;
    size_t account_length() const noexcept { return account_len_; }
    const uint8_t* token_data() const noexcept;
    size_t token_length() const noexcept { return token_len_; }

    // Zeroizes account and token buffers in-place with OPENSSL_cleanse, keeping identity/appID.
    void clear_secrets() noexcept;
    // Zeroizes all buffers and resets steam_id and app_id to 0.
    void clear() noexcept;

    bool owned_buffers_cleared() const noexcept;
    bool has_secrets() const noexcept { return !secrets_cleared_ && account_len_ > 0 && token_len_ > 0; }

private:
    friend class RdyAuth1Frame;

    uint64_t steam_id_{0};
    uint32_t app_id_{0};
    size_t account_len_{0};
    size_t token_len_{0};
    bool secrets_cleared_{true};
    std::vector<uint8_t> account_buf_;
    std::vector<uint8_t> token_buf_;
};

// RDYAUTH1 binary framing over stdin anonymous pipe (never argv/env/files).
// Wire format (28-byte big-endian header + ASCII payload + EOF):
//   [0..7]   "RDYAUTH1"
//   [8..11]  accountLen (u32be, 1..64)
//   [12..15] tokenLen   (u32be, 1..8192)
//   [16..23] steamID    (u64be, public individual desktop SteamID)
//   [24..27] appID      (u32be, 1..UINT32_MAX-1)
//   account  (accountLen bytes, [A-Za-z0-9_])
//   token    (tokenLen bytes, printable ASCII 33..126)
//   EOF      (no trailing bytes)
class RS_API RdyAuth1Frame final {
public:
    static constexpr std::string_view kMagic = "RDYAUTH1";
    static constexpr size_t kHeaderBytes = 28;
    static constexpr size_t kMinAccountBytes = 1;
    static constexpr size_t kMaxAccountBytes = 64;
    static constexpr size_t kMinTokenBytes = 1;
    static constexpr size_t kMaxTokenBytes = 8192;
    static constexpr size_t kMinFrameBytes = kHeaderBytes + kMinAccountBytes + kMinTokenBytes;
    static constexpr size_t kMaxFrameBytes = kHeaderBytes + kMaxAccountBytes + kMaxTokenBytes;
    static constexpr uint32_t kDefaultTimeoutMs = 3000;

    static bool is_valid_steam_id(uint64_t steam_id) noexcept;
    static bool is_valid_account(std::string_view account) noexcept;
    static bool is_valid_token(std::string_view token) noexcept;

    static bool encode(
        std::string_view account,
        std::string_view token,
        uint64_t steam_id,
        uint32_t app_id,
        std::vector<uint8_t>& out_wire);

    static RdyAuth1Status decode(
        std::span<const uint8_t> wire,
        RdyAuth1Credential& out_credential) noexcept;

    static RdyAuth1Status read_from_stdin(
        RdyAuth1Credential& out_credential,
        uint32_t timeout_ms = kDefaultTimeoutMs) noexcept;

#if !defined(_WIN32)
    static RdyAuth1Status read_from_fd(
        int fd,
        RdyAuth1Credential& out_credential,
        uint32_t timeout_ms = kDefaultTimeoutMs,
        bool require_fifo = true) noexcept;
#endif

    static void cleanse_memory(void* ptr, size_t size) noexcept;
};

} // namespace readysteam::game_integration
