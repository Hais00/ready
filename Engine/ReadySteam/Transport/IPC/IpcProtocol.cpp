// SPDX-License-Identifier: GPL-3.0-only
#include "IpcProtocol.hpp"

#include "Core/Crypto.hpp"
#include "Core/ErrorMapping.hpp"

#include <algorithm>
#include <cstring>

namespace readysteam::transport::ipc {

namespace {

bool valid_flags(uint16_t flags) noexcept {
    constexpr uint16_t mask = kIpcFlagResponse | kIpcFlagEvent | kIpcFlagError | kIpcFlagMore;
    const bool response = (flags & kIpcFlagResponse) != 0;
    const bool event = (flags & kIpcFlagEvent) != 0;
    const bool error = (flags & kIpcFlagError) != 0;
    const bool more = (flags & kIpcFlagMore) != 0;
    return (flags & ~mask) == 0 && !(event && response) && (!(error || more) || response) && !(error && more);
}


void write_u16_le(uint8_t* dst, uint16_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void write_u32_le(uint8_t* dst, uint32_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void write_u64_le(uint8_t* dst, uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) {
        dst[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
    }
}

uint16_t read_u16_le(const uint8_t* src) noexcept {
    return static_cast<uint16_t>(src[0]) |
           (static_cast<uint16_t>(src[1]) << 8);
}

uint32_t read_u32_le(const uint8_t* src) noexcept {
    return static_cast<uint32_t>(src[0]) |
           (static_cast<uint32_t>(src[1]) << 8) |
           (static_cast<uint32_t>(src[2]) << 16) |
           (static_cast<uint32_t>(src[3]) << 24);
}

uint64_t read_u64_le(const uint8_t* src) noexcept {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(src[i]) << (8 * i);
    }
    return v;
}

} // namespace

bool IpcProtocol::generate_session_secret(std::array<uint8_t, kIpcSecretBytes>& out_secret) noexcept {
    return core::random_bytes(out_secret);
}

bool IpcProtocol::encode_header(
    const IpcFrameHeader& header,
    std::span<uint8_t, kIpcHeaderBytes> out_bytes) noexcept {
    if (header.magic != kIpcMagic ||
        header.protocol_version != kIpcProtocolVersion ||
        !valid_flags(header.flags) || header.payload_length > kIpcMaxPayloadBytes) {
        return false;
    }

    uint8_t* p = out_bytes.data();
    std::memcpy(p, header.magic.data(), 4);
    write_u16_le(p + 4, header.protocol_version);
    write_u16_le(p + 6, header.flags);
    write_u32_le(p + 8, header.msg_type);
    write_u32_le(p + 12, header.payload_length);
    write_u64_le(p + 16, header.request_id);
    write_u64_le(p + 24, header.session_epoch);
    std::memcpy(p + 32, header.profile_uuid.data(), 16);
    return true;
}

IpcDecodeStatus IpcProtocol::decode_header(
    std::span<const uint8_t> bytes,
    IpcFrameHeader& out_header) noexcept {
    if (bytes.size() < kIpcHeaderBytes) {
        return IpcDecodeStatus::Truncated;
    }

    const uint8_t* p = bytes.data();
    if (std::memcmp(p, kIpcMagic.data(), 4) != 0) {
        return IpcDecodeStatus::BadMagic;
    }

    const uint16_t version = read_u16_le(p + 4);
    if (version != kIpcProtocolVersion) {
        return IpcDecodeStatus::BadVersion;
    }

    const auto flags = read_u16_le(p + 6);
    if (!valid_flags(flags)) return IpcDecodeStatus::BadFlags;

    const uint32_t payload_len = read_u32_le(p + 12);
    if (payload_len > kIpcMaxPayloadBytes) {
        return IpcDecodeStatus::OversizePayload;
    }

    out_header.magic = kIpcMagic;
    out_header.protocol_version = version;
    out_header.flags = flags;
    out_header.msg_type = read_u32_le(p + 8);
    out_header.payload_length = payload_len;
    out_header.request_id = read_u64_le(p + 16);
    out_header.session_epoch = read_u64_le(p + 24);
    std::memcpy(out_header.profile_uuid.data(), p + 32, 16);
    return IpcDecodeStatus::Valid;
}

bool IpcProtocol::encode_frame(
    const IpcFrameHeader& header,
    std::span<const uint8_t> payload,
    std::span<const uint8_t, kIpcSecretBytes> session_secret,
    std::vector<uint8_t>& out_wire) {
    if (payload.size() > kIpcMaxPayloadBytes) {
        return false;
    }

    IpcFrameHeader normalized = header;
    normalized.magic = kIpcMagic;
    normalized.protocol_version = kIpcProtocolVersion;
    normalized.payload_length = static_cast<uint32_t>(payload.size());

    const size_t body_and_hdr = kIpcHeaderBytes + payload.size();
    std::vector<uint8_t> wire(body_and_hdr + kIpcHmacBytes);

    if (!encode_header(
            normalized,
            std::span<uint8_t, kIpcHeaderBytes>(wire.data(), kIpcHeaderBytes))) {
        return false;
    }

    if (!payload.empty()) {
        std::memcpy(wire.data() + kIpcHeaderBytes, payload.data(), payload.size());
    }

    std::array<uint8_t, kIpcHmacBytes> mac{};
    if (!core::hmac_sha256(
            session_secret,
            std::span<const uint8_t>(wire.data(), body_and_hdr),
            mac)) {
        return false;
    }

    std::memcpy(wire.data() + body_and_hdr, mac.data(), kIpcHmacBytes);
    out_wire = std::move(wire);
    return true;
}

bool IpcProtocol::verify_frame_hmac(
    std::span<const uint8_t> header_and_payload,
    std::span<const uint8_t, kIpcHmacBytes> mac_trailer,
    std::span<const uint8_t, kIpcSecretBytes> session_secret) noexcept {
    std::array<uint8_t, kIpcHmacBytes> expected{};
    if (!core::hmac_sha256(session_secret, header_and_payload, expected)) {
        return false;
    }
    return core::constant_time_equal(expected, mac_trailer);
}

IpcDecodeStatus IpcProtocol::decode_frame(
    std::span<const uint8_t> wire,
    std::span<const uint8_t, kIpcSecretBytes> session_secret,
    IpcFrame& out_frame) {
    IpcFrameHeader hdr;
    const IpcDecodeStatus hdr_status = decode_header(wire, hdr);
    if (hdr_status != IpcDecodeStatus::Valid) {
        return hdr_status;
    }

    const size_t expected_total = kIpcHeaderBytes + static_cast<size_t>(hdr.payload_length) + kIpcHmacBytes;
    if (wire.size() < expected_total) {
        return IpcDecodeStatus::Truncated;
    }
    if (wire.size() != expected_total) {
        return IpcDecodeStatus::BadHmac;
    }

    const size_t mac_offset = kIpcHeaderBytes + static_cast<size_t>(hdr.payload_length);
    if (!verify_frame_hmac(
            wire.subspan(0, mac_offset),
            std::span<const uint8_t, kIpcHmacBytes>(wire.data() + mac_offset, kIpcHmacBytes),
            session_secret)) {
        return IpcDecodeStatus::BadHmac;
    }

    out_frame.header = hdr;
    out_frame.payload.assign(
        wire.begin() + static_cast<std::ptrdiff_t>(kIpcHeaderBytes),
        wire.begin() + static_cast<std::ptrdiff_t>(mac_offset));
    return IpcDecodeStatus::Valid;
}

std::vector<uint8_t> IpcProtocol::encode_cancel_payload(uint64_t target_request_id) {
    std::vector<uint8_t> out(8);
    write_u64_le(out.data(), target_request_id);
    return out;
}

bool IpcProtocol::decode_cancel_payload(
    std::span<const uint8_t> payload,
    uint64_t& out_target_request_id) noexcept {
    if (payload.size() != 8) {
        return false;
    }
    out_target_request_id = read_u64_le(payload.data());
    return out_target_request_id != 0;
}

std::vector<uint8_t> IpcProtocol::encode_error_payload(const IpcErrorPayload& err) {
    const size_t detail_len = std::min<size_t>(err.detail_code.size(), 63);
    std::vector<uint8_t> out(18 + detail_len);
    write_u32_le(out.data() + 0, static_cast<uint32_t>(err.error));
    write_u32_le(out.data() + 4, err.steam_eresult);
    write_u32_le(out.data() + 8, err.reason_enum);
    write_u32_le(out.data() + 12, err.retry_after_sec);
    write_u16_le(out.data() + 16, static_cast<uint16_t>(detail_len));
    if (detail_len > 0) {
        std::memcpy(out.data() + 18, err.detail_code.data(), detail_len);
    }
    return out;
}

bool IpcProtocol::decode_error_payload(
    std::span<const uint8_t> payload,
    IpcErrorPayload& out_err) {
    if (payload.size() < 18) {
        return false;
    }
    const uint16_t detail_len = read_u16_le(payload.data() + 16);
    if (detail_len > 63 || payload.size() != 18 + static_cast<size_t>(detail_len)) {
        return false;
    }

    out_err.error = static_cast<rs_error_t>(read_u32_le(payload.data() + 0));
    out_err.steam_eresult = read_u32_le(payload.data() + 4);
    out_err.reason_enum = static_cast<rs_failure_reason_t>(read_u32_le(payload.data() + 8));
    out_err.retry_after_sec = read_u32_le(payload.data() + 12);
    if (detail_len > 0) {
        out_err.detail_code.assign(
            reinterpret_cast<const char*>(payload.data() + 18),
            detail_len);
    } else {
        out_err.detail_code.clear();
    }
    return true;
}

rs_result_info_t IpcProtocol::to_result_info(const IpcErrorPayload& err) noexcept {
    return core::make_result_info(
        err.error,
        err.steam_eresult,
        err.reason_enum,
        err.retry_after_sec,
        err.detail_code);
}

} // namespace readysteam::transport::ipc
