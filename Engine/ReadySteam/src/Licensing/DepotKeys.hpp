// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Crypto.hpp"
#include "Core/ErrorMapping.hpp"
#include "Core/Logging.hpp"
#include "Networking/SteamCMClient.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace readysteam::licensing {

struct DepotKeyResult {
    rs_error_t error{RS_ERR_NOT_AUTHORIZED};
    uint32_t depot_id{0};
    uint32_t steam_eresult{0};
    bool authorized{false};
    core::SecretBuffer key; // Ephemeral AES-256 depot key; cleared automatically on destruction or zeroize()
    std::string detail_code;

    void zeroize() noexcept {
        key.clear();
    }
};

struct DepotVerifyQuery {
    uint32_t depot_id{0};
    uint32_t source_app_id{0};
};

class DepotKeys final {
public:
    // Pure offline protobuf response parser (stores key in SecretBuffer, cleanses protobuf scratch)
    static DepotKeyResult parse_depot_key_response(
        uint32_t requested_depot_id,
        std::span<const uint8_t> serialized_response_body);

    // Online request via EMsg::ClientGetDepotDecryptionKey (5438 -> 5439)
    static DepotKeyResult fetch_depot_key(
        networking::SteamCMClient& cm_client,
        uint32_t depot_id,
        uint32_t app_id,
        const core::Logger* logger,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15));

    // Verifies decryption keys for all requested depots and immediately zeroizes keys
    static bool verify_depot_keys(
        networking::SteamCMClient& cm_client,
        const std::vector<DepotVerifyQuery>& depots,
        const core::Logger* logger,
        std::atomic<bool>& cancel_flag,
        rs_error_t& out_error,
        std::string& out_reason,
        std::chrono::milliseconds timeout = std::chrono::seconds(15));
};

} // namespace readysteam::licensing
