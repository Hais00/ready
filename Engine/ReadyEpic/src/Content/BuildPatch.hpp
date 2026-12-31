// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace ready::epic::content {

using Guid = std::array<std::uint32_t, 4>;
using SHA1 = std::array<unsigned char, 20>;
using SHA256 = std::array<unsigned char, 32>;

struct Chunk {
    Guid guid{};
    Guid secretGuid{};
    SHA1 sha{};
    std::uint64_t rollingHash{};
    std::uint64_t downloadSize{};
    std::uint32_t windowSize{};
    std::uint8_t group{};

    std::string path(std::uint32_t feature) const;
};

struct Part {
    Guid guid{};
    std::uint32_t offset{};
    std::uint32_t size{};
};

struct File {
    std::string path;
    std::string symlink;
    SHA1 sha{};
    SHA256 sha256{};
    std::vector<std::string> tags;
    std::vector<Part> parts;
    std::uint64_t size{};
    std::uint8_t flags{};
};

struct Prerequisite {
    std::vector<std::string> ids;
    std::string name;
    std::string path;
    std::string arguments;
};

struct Manifest {
    std::uint32_t feature{};
    std::string appName;
    std::string buildVersion;
    std::string buildID;
    std::string launchExecutable;
    std::string launchCommand;
    Prerequisite prerequisite;
    std::map<Guid, Chunk> chunks;
    std::vector<File> files;
    std::map<std::string, std::string> custom;
};

inline constexpr std::size_t manifestLimit = 64 * 1024 * 1024;
inline constexpr std::size_t chunkLimit = 32 * 1024 * 1024;

Manifest parseManifest(std::string_view bytes, bool normalizeWindowsPaths = false);
std::string parseChunk(std::string_view bytes, const Chunk& expected);
SHA1 sha1(std::string_view bytes);
SHA256 sha256(std::string_view bytes);
std::string hex(std::string_view bytes);
template<std::size_t Size>
std::string hex(const std::array<unsigned char, Size>& bytes) {
    return hex({reinterpret_cast<const char*>(bytes.data()), Size});
}

// Use for manifest-derived paths before creating or reading filesystem entries.
bool relativePath(std::string_view path);

} // namespace ready::epic::content
