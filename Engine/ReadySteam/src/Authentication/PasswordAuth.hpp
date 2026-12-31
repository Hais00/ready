// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Authentication/AuthSession.hpp"
#include "Authentication/AuthTypes.hpp"
#include "Core/Logging.hpp"
#include "Networking/SteamCMClient.hpp"

#include <atomic>
#include <functional>
#include <string>

namespace readysteam::auth {

class PasswordAuth final {
public:
    using TimePoint = std::chrono::steady_clock::time_point;
    // The provider owns the local prompt. It returns a submitted code or a
    // request to poll for mobile approval at the server's next poll interval.
    using GuardProvider = std::function<rs_error_t(
        uint8_t offered, rs_guard_method_t preferred, bool previous_incorrect,
        TimePoint next_poll, TimePoint deadline, rs_guard_method_t& method, std::string& code)>;

    static AuthResult authenticate(
        networking::SteamCMClient& cm_client,
        const core::Logger* logger,
        CredentialsAuthRequest& request,
        const GuardProvider& guard,
        std::atomic<bool>& cancel_flag);
};

} // namespace readysteam::auth
