// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Authentication/AuthTypes.hpp"
#include "Core/Logging.hpp"
#include "Networking/SteamCMClient.hpp"

#include "steammessages_auth.steamclient.pb.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace readysteam::auth {

struct PollSessionParams {
    uint64_t client_id{0};
    std::vector<uint8_t> request_id;
    float interval_sec{5.0f};
    std::chrono::milliseconds timeout{std::chrono::seconds(30)};
    std::string initial_challenge_url;
    std::function<void()> on_remote_interaction;

    void observe_interaction(bool interacted) {
        if (interacted && on_remote_interaction) {
            auto notify = std::move(on_remote_interaction);
            on_remote_interaction = {};
            notify();
        }
    }
};

class AuthSession final {
public:
    using ChallengeUrlCallback = std::function<void(const std::string& url)>;

    static bool is_valid_qr_url(const std::string& url) noexcept;

    static AuthResult poll_once(
        networking::SteamCMClient& cm_client,
        const core::Logger* logger,
        uint64_t& client_id,
        const std::vector<uint8_t>& request_id,
        std::string& last_challenge_url,
        const ChallengeUrlCallback& on_challenge_url_changed,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds rpc_timeout = std::chrono::seconds(15));

    static AuthResult poll_until_complete(
        networking::SteamCMClient& cm_client,
        const core::Logger* logger,
        PollSessionParams params,
        const ChallengeUrlCallback& on_challenge_url_changed,
        std::atomic<bool>& cancel_flag);

    static bool serialize_proto(const google::protobuf::MessageLite& msg, std::vector<uint8_t>& out);
};

} // namespace readysteam::auth
