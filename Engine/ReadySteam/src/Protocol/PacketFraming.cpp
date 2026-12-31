// SPDX-License-Identifier: GPL-3.0-only
#include "Protocol/PacketFraming.hpp"
#include "Protocol/Compression.hpp"

#include <cstring>

namespace readysteam::protocol {

namespace {

inline constexpr size_t kMaxProtoHeaderBytes = 4u * 1024u * 1024u;
inline constexpr size_t kMaxMultiSubPackets = 4096u;

uint16_t read_u16_le(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_u32_le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

int32_t read_i32_le(const uint8_t* p) noexcept {
    return static_cast<int32_t>(read_u32_le(p));
}

uint64_t read_u64_le(const uint8_t* p) noexcept {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (8 * i);
    }
    return v;
}

void append_u16_le(std::vector<uint8_t>& dst, uint16_t v) {
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void append_u32_le(std::vector<uint8_t>& dst, uint32_t v) {
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

void append_i32_le(std::vector<uint8_t>& dst, int32_t v) {
    append_u32_le(dst, static_cast<uint32_t>(v));
}

void append_u64_le(std::vector<uint8_t>& dst, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        dst.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
    }
}

bool is_basic_msg_hdr_emsg(EMsg emsg) noexcept {
    return emsg == EMsg::ChannelEncryptRequest ||
           emsg == EMsg::ChannelEncryptResponse ||
           emsg == EMsg::ChannelEncryptResult;
}

bool expand_multi_recursive(
    const DecodedPacket& multi_packet,
    const std::function<bool(DecodedPacket&&)>& on_packet,
    size_t depth,
    size_t max_depth) {
    if (multi_packet.emsg != EMsg::Multi || !multi_packet.is_proto || depth > max_depth) {
        return false;
    }

    CMsgMulti multi;
    if (!multi.ParseFromArray(multi_packet.body.data(), static_cast<int>(multi_packet.body.size()))) {
        return false;
    }

    const auto& raw_body = multi.message_body();
    std::vector<uint8_t> inflated;
    std::span<const uint8_t> stream_bytes;

    if (multi.has_size_unzipped() && multi.size_unzipped() > 0) {
        if (multi.size_unzipped() > kMaxDecompressedBytes) {
            return false;
        }
        if (!gzip_inflate(
                std::span<const uint8_t>(
                    reinterpret_cast<const uint8_t*>(raw_body.data()),
                    raw_body.size()),
                inflated,
                kMaxDecompressedBytes)) {
            return false;
        }
        stream_bytes = inflated;
    } else {
        stream_bytes = std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(raw_body.data()),
            raw_body.size());
    }

    size_t offset = 0;
    size_t count = 0;
    while (offset < stream_bytes.size()) {
        if (offset + 4 > stream_bytes.size() || ++count > kMaxMultiSubPackets) {
            return false;
        }
        const uint32_t sub_size = read_u32_le(stream_bytes.data() + offset);
        offset += 4;
        if (sub_size == 0 || sub_size > stream_bytes.size() - offset) {
            return false;
        }
        DecodedPacket sub;
        if (!decode_packet(stream_bytes.subspan(offset, sub_size), sub)) {
            return false;
        }
        offset += sub_size;

        if (sub.emsg == EMsg::Multi) {
            if (!expand_multi_recursive(sub, on_packet, depth + 1, max_depth)) {
                return false;
            }
        } else {
            if (!on_packet(std::move(sub))) {
                return false;
            }
        }
    }

    return true;
}

} // namespace

bool decode_packet(std::span<const uint8_t> frame, DecodedPacket& out) {
    if (frame.size() < 4) {
        return false;
    }

    const uint32_t raw_emsg = read_u32_le(frame.data());
    const EMsg emsg = strip_proto_mask(raw_emsg);
    const bool proto_flag = is_proto_emsg(raw_emsg);

    DecodedPacket pkt;
    pkt.emsg = emsg;

    if (is_basic_msg_hdr_emsg(emsg)) {
        if (frame.size() < 20) {
            return false;
        }
        pkt.is_proto = false;
        pkt.is_extended = false;
        pkt.target_job_id = read_u64_le(frame.data() + 4);
        pkt.source_job_id = read_u64_le(frame.data() + 12);
        pkt.body.assign(frame.begin() + 20, frame.end());
        out = std::move(pkt);
        return true;
    }

    if (proto_flag) {
        if (frame.size() < 8) {
            return false;
        }
        const int32_t header_len = read_i32_le(frame.data() + 4);
        if (header_len < 0 ||
            static_cast<size_t>(header_len) > kMaxProtoHeaderBytes ||
            static_cast<size_t>(header_len) > frame.size() - 8) {
            return false;
        }
        if (header_len > 0 &&
            !pkt.proto_header.ParseFromArray(frame.data() + 8, header_len)) {
            return false;
        }
        pkt.is_proto = true;
        pkt.is_extended = false;
        pkt.target_job_id = pkt.proto_header.has_jobid_target()
            ? pkt.proto_header.jobid_target()
            : kInvalidJobId;
        pkt.source_job_id = pkt.proto_header.has_jobid_source()
            ? pkt.proto_header.jobid_source()
            : kInvalidJobId;
        pkt.steam_id = pkt.proto_header.has_steamid() ? pkt.proto_header.steamid() : 0;
        pkt.session_id = pkt.proto_header.has_client_sessionid()
            ? pkt.proto_header.client_sessionid()
            : 0;
        const size_t body_offset = 8u + static_cast<size_t>(header_len);
        pkt.body.assign(frame.begin() + static_cast<std::ptrdiff_t>(body_offset), frame.end());
        out = std::move(pkt);
        return true;
    }

    // ExtendedClientMsgHdr (36 bytes) vs fallback MsgHdr (20 bytes)
    if (frame.size() >= kExtendedHeaderSize &&
        frame[4] == kExtendedHeaderSize &&
        frame[23] == kExtendedHeaderCanary) {
        const uint16_t hdr_ver = read_u16_le(frame.data() + 5);
        if (hdr_ver != kExtendedHeaderVersion) {
            return false;
        }
        pkt.is_proto = false;
        pkt.is_extended = true;
        pkt.target_job_id = read_u64_le(frame.data() + 7);
        pkt.source_job_id = read_u64_le(frame.data() + 15);
        pkt.steam_id = read_u64_le(frame.data() + 24);
        pkt.session_id = read_i32_le(frame.data() + 32);
        pkt.body.assign(frame.begin() + kExtendedHeaderSize, frame.end());
        out = std::move(pkt);
        return true;
    }

    if (frame.size() >= 20) {
        pkt.is_proto = false;
        pkt.is_extended = false;
        pkt.target_job_id = read_u64_le(frame.data() + 4);
        pkt.source_job_id = read_u64_le(frame.data() + 12);
        pkt.body.assign(frame.begin() + 20, frame.end());
        out = std::move(pkt);
        return true;
    }

    return false;
}

bool expand_multi_packet(
    const DecodedPacket& multi_packet,
    const std::function<bool(DecodedPacket&&)>& on_packet,
    size_t max_depth) {
    if (!on_packet) {
        return false;
    }
    return expand_multi_recursive(multi_packet, on_packet, 0, max_depth);
}

std::vector<uint8_t> encode_proto_packet(
    EMsg emsg,
    const CMsgProtoBufHeader& header,
    std::span<const uint8_t> body) {
    const size_t proto_size = header.ByteSizeLong();
    std::vector<uint8_t> frame;
    frame.reserve(8 + proto_size + body.size());
    append_u32_le(frame, with_proto_mask(emsg, true));
    append_i32_le(frame, static_cast<int32_t>(proto_size));
    if (proto_size > 0) {
        const size_t offset = frame.size();
        frame.resize(offset + proto_size);
        header.SerializeWithCachedSizesToArray(frame.data() + offset);
    }
    frame.insert(frame.end(), body.begin(), body.end());
    return frame;
}

std::vector<uint8_t> encode_extended_packet(
    const ExtendedClientMsgHdr& header,
    std::span<const uint8_t> body) {
    std::vector<uint8_t> frame;
    frame.reserve(kExtendedHeaderSize + body.size());
    append_u32_le(frame, with_proto_mask(header.msg, false));
    frame.push_back(header.header_size);
    append_u16_le(frame, header.header_version);
    append_u64_le(frame, header.target_job_id);
    append_u64_le(frame, header.source_job_id);
    frame.push_back(header.header_canary);
    append_u64_le(frame, header.steam_id);
    append_i32_le(frame, header.session_id);
    frame.insert(frame.end(), body.begin(), body.end());
    return frame;
}

std::vector<uint8_t> encode_msg_hdr_packet(
    const MsgHdr& header,
    std::span<const uint8_t> body) {
    std::vector<uint8_t> frame;
    frame.reserve(20 + body.size());
    append_u32_le(frame, with_proto_mask(header.msg, false));
    append_u64_le(frame, header.target_job_id);
    append_u64_le(frame, header.source_job_id);
    frame.insert(frame.end(), body.begin(), body.end());
    return frame;
}

} // namespace readysteam::protocol
