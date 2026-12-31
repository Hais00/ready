// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace readysteam::core {

void copy_bounded(char* dst, size_t dst_size, std::string_view src) noexcept;

template <size_t N>
inline void copy_bounded(char (&dst)[N], std::string_view src) noexcept {
    copy_bounded(dst, N, src);
}

std::string hex_encode(std::span<const uint8_t> bytes, bool uppercase = false);
bool hex_decode(std::string_view hex, std::vector<uint8_t>& out);

std::string format_uuid(std::span<const uint8_t, 16> uuid);
bool parse_uuid(std::string_view text, std::array<uint8_t, 16>& out) noexcept;

bool is_valid_individual_steam_id(uint64_t steam_id) noexcept;

std::string_view trim(std::string_view s) noexcept;
std::string ascii_tolower(std::string_view s);
bool ascii_iequals(std::string_view a, std::string_view b) noexcept;

} // namespace readysteam::core
