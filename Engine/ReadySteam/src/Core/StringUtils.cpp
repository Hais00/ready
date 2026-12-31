// SPDX-License-Identifier: GPL-3.0-only
#include "Core/StringUtils.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace readysteam::core {

namespace {

int hex_nibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

} // namespace

void copy_bounded(char* dst, size_t dst_size, std::string_view src) noexcept {
    if (!dst || dst_size == 0) {
        return;
    }
    const size_t n = std::min(src.size(), dst_size - 1);
    if (n > 0) {
        std::memcpy(dst, src.data(), n);
    }
    dst[n] = '\0';
}

std::string hex_encode(std::span<const uint8_t> bytes, bool uppercase) {
    static constexpr char kLower[] = "0123456789abcdef";
    static constexpr char kUpper[] = "0123456789ABCDEF";
    const char* table = uppercase ? kUpper : kLower;

    std::string out;
    out.resize(bytes.size() * 2);
    for (size_t i = 0; i < bytes.size(); ++i) {
        const uint8_t b = bytes[i];
        out[2 * i] = table[(b >> 4) & 0x0Fu];
        out[2 * i + 1] = table[b & 0x0Fu];
    }
    return out;
}

bool hex_decode(std::string_view hex, std::vector<uint8_t>& out) {
    if ((hex.size() % 2) != 0) {
        return false;
    }
    std::vector<uint8_t> decoded;
    decoded.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = hex_nibble(hex[i]);
        const int lo = hex_nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        decoded.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    out = std::move(decoded);
    return true;
}

std::string format_uuid(std::span<const uint8_t, 16> uuid) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(36);
    for (size_t i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            out.push_back('-');
        }
        out.push_back(kHex[(uuid[i] >> 4) & 0x0Fu]);
        out.push_back(kHex[uuid[i] & 0x0Fu]);
    }
    return out;
}

bool parse_uuid(std::string_view text, std::array<uint8_t, 16>& out) noexcept {
    if (text.size() != 36) {
        return false;
    }
    std::array<uint8_t, 16> parsed{};
    size_t byte_idx = 0;
    for (size_t i = 0; i < text.size();) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (text[i] != '-') {
                return false;
            }
            ++i;
            continue;
        }
        if (i + 1 >= text.size() || byte_idx >= 16) {
            return false;
        }
        const int hi = hex_nibble(text[i]);
        const int lo = hex_nibble(text[i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        parsed[byte_idx++] = static_cast<uint8_t>((hi << 4) | lo);
        i += 2;
    }
    if (byte_idx != 16) {
        return false;
    }
    out = parsed;
    return true;
}

bool is_valid_individual_steam_id(uint64_t steam_id) noexcept {
    const uint64_t universe = (steam_id >> 56) & 0xFFu;
    const uint64_t account_type = (steam_id >> 52) & 0xFu;
    const uint64_t instance = (steam_id >> 32) & 0xFFFFFu;
    const uint32_t account_id = static_cast<uint32_t>(steam_id & 0xFFFFFFFFu);
    return universe == 1u && account_type == 1u && instance == 1u && account_id != 0u;
}

std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

std::string ascii_tolower(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return out;
}

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

} // namespace readysteam::core
