// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace readysteam::protocol {

inline constexpr size_t kMaxDecompressedBytes = 64u * 1024u * 1024u; // 64 MiB

bool gzip_inflate(
    std::span<const uint8_t> compressed,
    std::vector<uint8_t>& out,
    size_t max_output_bytes = kMaxDecompressedBytes);

bool zlib_inflate(
    std::span<const uint8_t> compressed,
    std::vector<uint8_t>& out,
    size_t max_output_bytes = kMaxDecompressedBytes);

bool raw_deflate_inflate(
    std::span<const uint8_t> compressed,
    std::vector<uint8_t>& out,
    size_t max_output_bytes = kMaxDecompressedBytes);

bool zstd_decompress(
    std::span<const uint8_t> compressed,
    std::vector<uint8_t>& out,
    size_t max_output_bytes = kMaxDecompressedBytes);

} // namespace readysteam::protocol
