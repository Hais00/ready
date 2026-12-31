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

class QRAuth final {
public:
    using QRChallengeCallback = std::function<void(const std::string& challenge_url)>;

    static AuthResult authenticate(
        networking::SteamCMClient& cm_client,
        const core::Logger* logger,
        const QRAuthRequest& request,
        const QRChallengeCallback& on_qr_challenge,
        std::atomic<bool>& cancel_flag,
        std::function<void()> on_remote_interaction = {});
};

} // namespace readysteam::auth
