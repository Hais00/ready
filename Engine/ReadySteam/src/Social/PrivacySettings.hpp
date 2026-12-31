// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Networking/SteamCMClient.hpp"
#include "Protocol/JobRegistry.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include "steammessages_player.steamclient.pb.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>

namespace readysteam::social {

struct PrivacySettingsResult {
    rs_error_t error{RS_OK};
    rs_result_info_t result_info{};
    rs_privacy_settings_t settings{RS_STRUCT_HEADER_INIT(rs_privacy_settings_t),
        RS_PRIVACY_UNKNOWN, RS_PRIVACY_UNKNOWN, RS_PRIVACY_UNKNOWN,
        false, false, false, {0}};
};

struct PresenceDetailsResult {
    rs_error_t error{RS_OK};
    rs_result_info_t result_info{};
    rs_presence_details_t details{RS_STRUCT_HEADER_INIT(rs_presence_details_t),
        false, false, false, false, RS_PERSONA_OFFLINE, 0, 0, 0};
};

class PrivacySettings final {
public:
    using RpcSender = std::function<uint64_t(
        std::string_view method_name,
        std::span<const uint8_t> request_bytes,
        protocol::JobRegistry::Callback callback,
        std::chrono::milliseconds timeout)>;

    // Pure normalization & projection helpers (testable offline)
    static rs_privacy_level_t normalize_privacy(bool present, int32_t wire_value) noexcept;

    static rs_privacy_settings_t project_privacy_settings(
        const ::CPlayer_GetPrivacySettings_Response& response) noexcept;

    static PresenceDetailsResult project_player_link_details(
        uint64_t self_steam_id,
        const ::CPlayer_GetPlayerLinkDetails_Response& response) noexcept;

    // Live RPCs
    static PrivacySettingsResult fetch_privacy_settings(
        networking::SteamCMClient& cm_client,
        const core::Logger* logger,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15),
        const RpcSender& custom_rpc = {});

    static PresenceDetailsResult fetch_presence_details(
        networking::SteamCMClient& cm_client,
        uint64_t self_steam_id,
        const core::Logger* logger,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15),
        const RpcSender& custom_rpc = {});
};

} // namespace readysteam::social
