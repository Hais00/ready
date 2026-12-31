// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Protocol/EMsg.hpp"

#include "steammessages_base.pb.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <span>
#include <vector>

namespace readysteam::protocol {

inline constexpr uint64_t kInvalidJobId = std::numeric_limits<uint64_t>::max();
inline constexpr uint32_t kCurrentProtocolVersion = 65580u;
inline constexpr uint8_t kExtendedHeaderSize = 36u;
inline constexpr uint16_t kExtendedHeaderVersion = 2u;
inline constexpr uint8_t kExtendedHeaderCanary = 239u;

struct MsgHdr {
    EMsg msg{EMsg::Invalid};
    uint64_t target_job_id{kInvalidJobId};
    uint64_t source_job_id{kInvalidJobId};
};

struct ExtendedClientMsgHdr {
    EMsg msg{EMsg::Invalid};
    uint8_t header_size{kExtendedHeaderSize};
    uint16_t header_version{kExtendedHeaderVersion};
    uint64_t target_job_id{kInvalidJobId};
    uint64_t source_job_id{kInvalidJobId};
    uint8_t header_canary{kExtendedHeaderCanary};
    uint64_t steam_id{0};
    int32_t session_id{0};
};

struct DecodedPacket {
    EMsg emsg{EMsg::Invalid};
    bool is_proto{false};
    bool is_extended{false};
    uint64_t target_job_id{kInvalidJobId};
    uint64_t source_job_id{kInvalidJobId};
    uint64_t steam_id{0};
    int32_t session_id{0};
    CMsgProtoBufHeader proto_header;
    std::vector<uint8_t> body;
};

bool decode_packet(std::span<const uint8_t> frame, DecodedPacket& out);

bool expand_multi_packet(
    const DecodedPacket& multi_packet,
    const std::function<bool(DecodedPacket&&)>& on_packet,
    size_t max_depth = 4);

std::vector<uint8_t> encode_proto_packet(
    EMsg emsg,
    const CMsgProtoBufHeader& header,
    std::span<const uint8_t> body);

std::vector<uint8_t> encode_extended_packet(
    const ExtendedClientMsgHdr& header,
    std::span<const uint8_t> body);

std::vector<uint8_t> encode_msg_hdr_packet(
    const MsgHdr& header,
    std::span<const uint8_t> body);

} // namespace readysteam::protocol
