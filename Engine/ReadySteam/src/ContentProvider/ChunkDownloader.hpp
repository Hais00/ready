// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "ContentProvider/CDNClient.hpp"
#include "ContentProvider/DepotManifest.hpp"
#include "Core/Logging.hpp"

#include <ReadySteam/ReadySteamTypes.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace readysteam::content_provider {

struct ChunkDownloadProgress {
    uint64_t bytes_completed{0};
    uint64_t bytes_total{0};
    uint64_t network_bytes_received{0};
    std::string current_file;
    std::string phase;
};

struct ChunkDownloadSummary {
    uint64_t files_written{0};
    uint64_t directories_created{0};
    uint64_t symlinks_created{0};
    uint64_t chunks_decoded{0};
    uint64_t bytes_written{0};
    uint64_t network_bytes_received{0};
};

class ChunkDownloader final {
public:
    static constexpr size_t kMaxChunkUncompressedBytes = 64u * 1024u * 1024u;

    using ChunkFetchFn = std::function<rs_error_t(
        const DepotChunkData& chunk,
        std::vector<uint8_t>& out_encrypted_bytes,
        std::atomic<bool>& cancel_flag)>;

    using ProgressCallback = std::function<void(const ChunkDownloadProgress&)>;

    explicit ChunkDownloader(const core::Logger* logger = nullptr) noexcept : logger_(logger) {}

    // Decrypts AES-256 (ECB IV + CBC payload), decompresses VZa/VSZa/PKZip, and verifies
    // uncompressed size, Adler-32 (when nonzero), and SHA-1 against chunk.sha.
    static rs_error_t decode_chunk(
        const DepotChunkData& chunk,
        std::span<const uint8_t> encrypted_bytes,
        std::span<const uint8_t, 32> depot_key,
        std::vector<uint8_t>& out_plain);

    // Decompresses an already-decrypted VZa (LZMA1), VSZa (Zstd), raw Zstd, or PKZip chunk payload.
    static rs_error_t decompress_payload(
        std::span<const uint8_t> compressed_payload,
        uint32_t expected_uncompressed_size,
        std::vector<uint8_t>& out_plain);

    // Validates a relative manifest path and splits it into safe non-empty path segments.
    static bool is_safe_relative_path(
        std::string_view rel_path,
        std::vector<std::string>& out_parts) noexcept;

    // Downloads, verifies, stages atomically, and installs all entries in a decrypted DepotManifest.
    rs_error_t download_manifest_files(
        const DepotManifest& manifest,
        std::span<const uint8_t, 32> depot_key,
        const std::filesystem::path& install_dir,
        const ChunkFetchFn& fetch_chunk,
        const ProgressCallback& on_progress,
        std::atomic<bool>& cancel_flag,
        ChunkDownloadSummary* out_summary = nullptr) const;

    rs_error_t download_manifest_files(
        const DepotManifest& manifest,
        std::span<const uint8_t, 32> depot_key,
        const std::filesystem::path& install_dir,
        const CDNClient& cdn_client,
        const CDNServerInfo& server,
        std::string_view cdn_auth_token,
        const ProgressCallback& on_progress,
        std::atomic<bool>& cancel_flag,
        ChunkDownloadSummary* out_summary = nullptr,
        const CDNServerInfo* proxy_server = nullptr,
        bool allow_insecure_http_for_tests = false) const;

    // Test/fixture helpers for synthetic encrypted depot chunks.
    enum class TestCompression {
        VZstd,
        PKZipStored,
        PKZipDeflate,
    };

    static bool encrypt_chunk_for_test(
        std::span<const uint8_t, 32> depot_key,
        std::span<const uint8_t> plaintext,
        TestCompression compression,
        std::vector<uint8_t>& out_encrypted_chunk,
        std::span<const uint8_t> iv_override = {});

    static bool encrypt_raw_payload_for_test(
        std::span<const uint8_t, 32> depot_key,
        std::span<const uint8_t> compressed_payload,
        std::vector<uint8_t>& out_encrypted_chunk,
        std::span<const uint8_t> iv_override = {});

private:
    const core::Logger* logger_{nullptr};
};

} // namespace readysteam::content_provider
