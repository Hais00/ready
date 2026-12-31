// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Content/BuildPatch.hpp"
#include "Core/Session.hpp"

#include <filesystem>
#include <map>
#include <sys/stat.h>

namespace ready::epic::cloud {
namespace fs = std::filesystem;
constexpr std::uint64_t saveLimit = 512ULL * 1024 * 1024;
constexpr std::size_t entryLimit = 4096;

using Filter = std::function<bool(std::string_view)>;
using Entries = std::map<std::string, std::pair<std::uint64_t, content::SHA1>>;

struct Stamp {
    std::uint64_t device, inode, mode, owner, size;
    std::int64_t modified, modifiedNanos, changed, changedNanos;
    bool operator==(const Stamp&) const = default;
};

struct Scan {
    Entries entries;
    std::map<std::string, Stamp> stamps;
    Stamp root{};
};

class Folder {
public:
    explicit Folder(const fs::path& parent, bool backup = false);
    ~Folder();
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
    const fs::path& path() const;
    void preserve();

private:
    fs::path path_;
    bool cleanup_ = true;
};

class Lock {
public:
    explicit Lock(const fs::path& directory);
    ~Lock();
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
private:
    int fd_ = -1;
};

bool safePathName(std::string_view path);
std::string foldedPath(std::string_view path);
fs::path validateRoot(const fs::path& directory, const fs::path& state);
fs::path privateFolders(const fs::path& root, const std::vector<std::string>& components);
Stamp readRootStamp(const fs::path& root);
std::string readStableFile(const fs::path& root, const std::string& name, std::uint64_t limit,
                           Stamp* stamp = nullptr);
void writeNewFile(const fs::path& target, std::string_view bytes, mode_t mode = 0600);
Scan scan(const fs::path& root, const Filter& filter, Session& session, const fs::path& clone = {},
          bool checkCancellation = true);
JSON fingerprint(const Entries& entries);
void durableTree(const fs::path& root);
void exchangeFolders(const fs::path& left, const fs::path& right);
}
