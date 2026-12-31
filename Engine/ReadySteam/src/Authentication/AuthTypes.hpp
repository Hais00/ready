// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Crypto.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <chrono>
#include <cstdint>
#include <string>

namespace readysteam::auth {

struct AuthCredentials {
    std::string account_name;
    core::SecretBuffer refresh_token;
    core::SecretBuffer access_token;
    std::string new_guard_data;
};

struct AuthResult {
    rs_error_t error{RS_OK};
    uint32_t steam_eresult{0};
    std::string detail_code;
    AuthCredentials credentials;
    bool had_remote_interaction{false};
};

struct GuardChallenge {
    rs_guard_method_t method{RS_GUARD_DEVICE_CODE};
    bool previous_incorrect{false};
    std::string challenge_id;
    std::string instructions;
};

struct QRAuthRequest {
    std::string device_friendly_name;
    bool persistent_session{true};
    std::chrono::milliseconds timeout{std::chrono::seconds(30)};
};

struct CredentialsAuthRequest {
    std::string username;
    core::SecretBuffer password;
    std::string device_friendly_name;
    bool persistent_session{true};
    std::string guard_data;
    std::chrono::milliseconds timeout{std::chrono::seconds(120)};
};

inline constexpr int32_t default_client_os_type() noexcept {
#if defined(__APPLE__)
    return -73; // EOSType::MacOS14
#elif defined(_WIN32)
    return 20;  // EOSType::Win11
#else
    return -203; // EOSType::LinuxUnknown
#endif
}

} // namespace readysteam::auth
