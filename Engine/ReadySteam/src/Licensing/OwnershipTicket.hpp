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

namespace readysteam::licensing {

struct OwnershipTicketEvaluation {
    rs_error_t error{RS_ERR_NOT_AUTHORIZED};
    uint32_t app_id{0};
    uint32_t steam_eresult{0};
    uint64_t steam_id{0};
    bool authorized{false};
    bool ownership_ticket_received{false};
    bool app_matched{false};
    bool steam_id_present{false};
    std::string ticket_sha256; // Lowercase 64-char hex SHA-256; raw ticket is never retained.
    std::string stage;
};

class OwnershipTicket final {
public:
    static OwnershipTicketEvaluation evaluate_and_zeroize(
        uint32_t requested_app_id,
        uint64_t session_steam_id,
        uint32_t raw_eresult,
        uint32_t response_app_id,
        core::SecretBuffer& ticket_bytes);

    static OwnershipTicketEvaluation evaluate_and_zeroize(
        uint32_t requested_app_id,
        uint64_t session_steam_id,
        uint32_t raw_eresult,
        uint32_t response_app_id,
        std::span<uint8_t> mutable_ticket_bytes);

    // Pure offline protobuf response parser & evaluator (zeroizes extracted ticket bytes immediately)
    static OwnershipTicketEvaluation parse_and_evaluate_ticket_response(
        uint32_t requested_app_id,
        uint64_t session_steam_id,
        std::span<const uint8_t> serialized_response_body);

    // Online request via EMsg::ClientGetAppOwnershipTicket (857 -> 858)
    static OwnershipTicketEvaluation fetch_and_evaluate(
        networking::SteamCMClient& cm_client,
        uint32_t app_id,
        const core::Logger* logger,
        std::atomic<bool>& cancel_flag,
        std::chrono::milliseconds timeout = std::chrono::seconds(15));
};

} // namespace readysteam::licensing
