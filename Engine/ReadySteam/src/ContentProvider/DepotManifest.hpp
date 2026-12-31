// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <ReadySteam/ReadySteamTypes.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace readysteam::content_provider {

enum class DepotFileFlag : uint32_t {
    None = 0,
    UserConfig = 1u << 0,
    VersionedUserConfig = 1u << 1,
    Encrypted = 1u << 2,
    ReadOnly = 1u << 3,
    Hidden = 1u << 4,
    Executable = 1u << 5,
    Directory = 1u << 6,
    CustomExecutable = 1u << 7,
    InstallScript = 1u << 8,
    Symlink = 1u << 9,
};

inline constexpr bool has_depot_flag(uint32_t flags, DepotFileFlag flag) noexcept {
    return (flags & static_cast<uint32_t>(flag)) != 0u;
}

struct DepotChunkData {
    std::array<uint8_t, 20> sha{};
    uint32_t crc{0};
    uint64_t offset{0};
    uint32_t cb_original{0};
    uint32_t cb_compressed{0};

    std::string sha_hex() const;
};

struct DepotFileEntry {
    std::string filename;
    uint64_t size{0};
    uint32_t flags{0};
    std::array<uint8_t, 20> sha_filename{};
    std::array<uint8_t, 20> sha_content{};
    std::string linktarget;
    std::vector<DepotChunkData> chunks;

    bool is_directory() const noexcept { return has_depot_flag(flags, DepotFileFlag::Directory); }
    bool is_executable() const noexcept { return has_depot_flag(flags, DepotFileFlag::Executable); }
    bool is_symlink() const noexcept { return has_depot_flag(flags, DepotFileFlag::Symlink); }
    bool is_hidden() const noexcept { return has_depot_flag(flags, DepotFileFlag::Hidden); }
    bool is_readonly() const noexcept { return has_depot_flag(flags, DepotFileFlag::ReadOnly); }
    bool is_install_script() const noexcept { return has_depot_flag(flags, DepotFileFlag::InstallScript); }
};

class DepotManifest final {
public:
    static constexpr uint32_t kPayloadMagic = 0x71F617D0u;
    static constexpr uint32_t kMetadataMagic = 0x1F4812BEu;
    static constexpr uint32_t kSignatureMagic = 0x1B81B817u;
    static constexpr uint32_t kEndOfManifestMagic = 0x32C415ABu;
    static constexpr size_t kMaxManifestBytes = 64u * 1024u * 1024u;

    uint32_t depot_id{0};
    uint64_t manifest_gid{0};
    uint32_t creation_time{0};
    bool filenames_encrypted{false};
    uint64_t cb_disk_original{0};
    uint64_t cb_disk_compressed{0};
    uint32_t unique_chunks{0};
    uint32_t crc_encrypted{0};
    uint32_t crc_clear{0};
    std::vector<uint8_t> signature;
    std::vector<DepotFileEntry> files;

    // Parses raw binary, ZIP-wrapped, Zstd-wrapped, or zlib-wrapped depot manifest payloads.
    static bool parse(std::span<const uint8_t> raw_bytes, DepotManifest& out, rs_error_t* out_error = nullptr);

    // Decrypts encrypted filenames (and link targets) in-place using the 32-byte depot key.
    bool decrypt_filenames(std::span<const uint8_t, 32> depot_key);

    // Helper to serialize a manifest in Steam binary format for tests/fixtures.
    bool serialize_for_test(std::vector<uint8_t>& out) const;

    // Helper to encrypt plaintext filenames (and link targets) using AES-256 ECB+CBC for tests/fixtures.
    static bool encrypt_name_for_test(
        std::span<const uint8_t, 32> depot_key,
        std::string_view plaintext_name,
        std::string& out_base64,
        std::span<const uint8_t> iv_override = {});
};

} // namespace readysteam::content_provider
