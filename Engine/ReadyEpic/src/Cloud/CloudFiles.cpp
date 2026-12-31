// SPDX-License-Identifier: GPL-3.0-only
#include "CloudFiles.hpp"

#include <cerrno>
#include <fcntl.h>
#include <set>
#include <sys/file.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#endif

namespace ready::epic::cloud {
namespace {
[[noreturn]] void localFailure() {
    throw Error("cloud_local_file", "Could not read or publish the Epic save directory");
}
[[noreturn]] void unsafe() {
    throw Error("cloud_unsafe_path", "Unsafe Epic save path");
}

class FD {
public:
    explicit FD(int value) : value_(value) {
        if (value_ < 0) {
            localFailure();
        }
    }
    ~FD() { if (value_ >= 0) close(value_); }
    FD(const FD&) = delete;
    FD& operator=(const FD&) = delete;
    FD(FD&& other) noexcept : value_(std::exchange(other.value_, -1)) {}
    FD& operator=(FD&& other) noexcept {
        if (value_ >= 0) {
            close(value_);
        }
        value_ = std::exchange(other.value_, -1);
        return *this;
    }
    operator int() const { return value_; }
    int release() { return std::exchange(value_, -1); }
private:
    int value_;
};

int openDirAt(int parent, const fs::path& directory) {
    return openat(parent, directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
}

FD directoryFD(const fs::path& path) {
    if (!path.is_absolute() || path.native().find('\0') != path.native().npos ||
        path != path.lexically_normal()) {
        unsafe();
    }
    FD result(openDirAt(AT_FDCWD, "/"));
    for (const auto& part : path.relative_path()) {
        if (part.empty() || part == "." || part == "..") {
            unsafe();
        }
        result = FD(openDirAt(result, part));
    }
    return result;
}

struct stat statFD(int fd) {
    struct stat value{};
    if (fstat(fd, &value) != 0) {
        localFailure();
    }
    return value;
}

Stamp stamp(const struct stat& value) {
#if defined(__APPLE__)
    const auto& modified = value.st_mtimespec;
    const auto& changed = value.st_ctimespec;
#else
    const auto& modified = value.st_mtim;
    const auto& changed = value.st_ctim;
#endif
    return {static_cast<std::uint64_t>(value.st_dev), value.st_ino, value.st_mode,
            value.st_uid, static_cast<std::uint64_t>(value.st_size), modified.tv_sec,
            modified.tv_nsec, changed.tv_sec, changed.tv_nsec};
}

void requireOwnedDirectory(const struct stat& value) {
    if (value.st_uid != getuid() || !S_ISDIR(value.st_mode)) {
        unsafe();
    }
}

bool ancestor(const fs::path& candidate, const fs::path& child) {
    auto parentIterator = candidate.begin();
    auto childIterator = child.begin();
    for (; parentIterator != candidate.end() && childIterator != child.end();
         ++parentIterator, ++childIterator) {
        if (*parentIterator != *childIterator) {
            return false;
        }
    }
    return parentIterator == candidate.end();
}
}

Folder::Folder(const fs::path& parent, bool backup) {
    auto name = (parent / (backup ? "save-XXXXXXXX" : ".ready-epic-cloud-XXXXXXXX")).string();
    auto* created = mkdtemp(name.data());
    if (!created) {
        localFailure();
    }
    path_ = created;
}
Folder::~Folder() {
    if (cleanup_) {
        std::error_code error;
        fs::remove_all(path_, error);
    }
}
const fs::path& Folder::path() const { return path_; }
void Folder::preserve() { cleanup_ = false; }

Lock::Lock(const fs::path& directory) {
    auto parent = directoryFD(directory);
    FD file(openat(parent, ".sync.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600));
    const auto info = statFD(file);
    if (!S_ISREG(info.st_mode) || info.st_uid != getuid() || info.st_nlink != 1 ||
        (info.st_mode & 0777) != 0600) {
        unsafe();
    }
    if (flock(file, LOCK_EX | LOCK_NB) != 0) {
        throw Error("cloud_busy", "Another Epic save transaction is active");
    }
    fd_ = file.release();
}
Lock::~Lock() { if (fd_ >= 0) close(fd_); }

bool safePathName(std::string_view path) {
    return path.size() <= 1024 && content::relativePath(path);
}

std::string foldedPath(std::string_view path) {
#if defined(__APPLE__)
    auto source = CFStringCreateWithBytes(kCFAllocatorDefault,
        reinterpret_cast<const UInt8*>(path.data()), path.size(), kCFStringEncodingUTF8, false);
    if (!source) {
        unsafe();
    }
    auto value = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, source);
    CFRelease(source);
    if (!value) {
        localFailure();
    }
    CFStringNormalize(value, kCFStringNormalizationFormC);
    CFStringFold(value, kCFCompareCaseInsensitive, nullptr);
    std::string result(CFStringGetMaximumSizeForEncoding(CFStringGetLength(value),
        kCFStringEncodingUTF8) + 1, '\0');
    const auto ok = CFStringGetCString(value, result.data(), result.size(), kCFStringEncodingUTF8);
    CFRelease(value);
    if (!ok) {
        unsafe();
    }
    result.resize(std::char_traits<char>::length(result.c_str()));
    return result;
#else
    std::string result(path);
    for (char& ch : result) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
    }
    return result;
#endif
}

fs::path validateRoot(const fs::path& directory, const fs::path& state) {
    if (directory == directory.root_path() || ancestor(directory, state)) {
        unsafe();
    }
    requireOwnedDirectory(statFD(directoryFD(directory)));
    const auto stateInfo = statFD(directoryFD(state));
    requireOwnedDirectory(stateInfo);
    if ((stateInfo.st_mode & 0777) != 0700) {
        unsafe();
    }
    return directory;
}

fs::path privateFolders(const fs::path& root, const std::vector<std::string>& components) {
    auto current = directoryFD(root);
    auto output = root;
    for (const auto& component : components) {
        if (!safePathName(component) || component.find('/') != component.npos) {
            unsafe();
        }
        if (mkdirat(current, component.c_str(), 0700) != 0 && errno != EEXIST) {
            localFailure();
        }
        FD next(openDirAt(current, component));
        const auto info = statFD(next);
        requireOwnedDirectory(info);
        if ((info.st_mode & 0777) != 0700) {
            unsafe();
        }
        output /= component;
        current = std::move(next);
    }
    return output;
}

Stamp readRootStamp(const fs::path& root) {
    const auto info = statFD(directoryFD(root));
    requireOwnedDirectory(info);
    return stamp(info);
}

std::string readStableFile(const fs::path& root, const std::string& name, std::uint64_t limit,
                           Stamp* outputStamp) {
    if (!safePathName(name)) {
        unsafe();
    }
    auto directory = directoryFD(root);
    const fs::path path(name);
    for (const auto& part : path.parent_path()) {
        directory = FD(openDirAt(directory, part));
    }
    const auto leaf = path.filename();
    FD file(openat(directory, leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    const auto before = statFD(file);
    if (!S_ISREG(before.st_mode) || before.st_uid != getuid() || before.st_nlink != 1 || before.st_size < 0) {
        unsafe();
    }
    const auto actionStamp = stamp(before);
    if (actionStamp.size > limit) {
        throw Error("cloud_file_too_large", "Epic save exceeds the size limit");
    }
    std::string bytes(actionStamp.size, '\0');
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto count = read(file, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            throw Error("cloud_version_changed", "Epic save changed during the operation");
        }
        offset += static_cast<std::size_t>(count);
    }
    struct stat published{};
    if (fstatat(directory, leaf.c_str(), &published, AT_SYMLINK_NOFOLLOW) != 0 ||
        stamp(published) != actionStamp || stamp(statFD(file)) != actionStamp) {
        throw Error("cloud_version_changed", "Epic save changed during the operation");
    }
    if (outputStamp) {
        *outputStamp = actionStamp;
    }
    return bytes;
}

void writeNewFile(const fs::path& target, std::string_view bytes, mode_t mode) {
    auto root = directoryFD(target.parent_path());
    const auto leaf = target.filename();
    FD file(openat(root, leaf.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode));
    while (!bytes.empty()) {
        const auto count = write(file, bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            localFailure();
        }
        bytes.remove_prefix(static_cast<std::size_t>(count));
    }
    if (fchmod(file, mode) != 0 || fsync(file) != 0) {
        localFailure();
    }
}

Scan scan(const fs::path& root, const Filter& filter, Session& session, const fs::path& clone,
          bool checkCancellation) {
    Scan result;
    result.root = readRootStamp(root);
    std::set<std::string> seen;
    std::uint64_t total = 0;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (checkCancellation) {
            session.checkCancelled();
        }
        const auto name = entry.path().lexically_relative(root).generic_string();
        if (!safePathName(name) || !seen.insert(foldedPath(name)).second || seen.size() > entryLimit) {
            unsafe();
        }
        struct stat info{};
        if (lstat(entry.path().c_str(), &info) != 0 || info.st_uid != getuid()) {
            unsafe();
        }
        if (S_ISDIR(info.st_mode)) {
            result.stamps.emplace(name, stamp(info));
            if (!clone.empty()) {
                fs::create_directory(clone / name);
            }
            continue;
        }
        if (!S_ISREG(info.st_mode)) {
            unsafe();
        }
        const bool selected = filter(name);
        if (!selected && clone.empty()) {
            result.stamps.emplace(name, stamp(info));
            continue;
        }
        Stamp fileStamp{};
        const auto data = readStableFile(root, name, saveLimit - total, &fileStamp);
        if (fileStamp != stamp(info)) {
            throw Error("cloud_version_changed", "Epic save changed during the operation");
        }
        total += data.size();
        result.stamps.emplace(name, fileStamp);
        if (selected) {
            result.entries.emplace(name, std::pair<std::uint64_t, content::SHA1>{data.size(), content::sha1(data)});
        }
        if (!clone.empty()) {
            writeNewFile(clone / name, data, info.st_mode & 0777);
        }
    }
    if (readRootStamp(root) != result.root) {
        throw Error("cloud_version_changed", "Epic save changed during the operation");
    }
    return result;
}

JSON fingerprint(const Entries& entries) {
    if (entries.empty()) {
        return nullptr;
    }
    JSON data = JSON::array();
    for (const auto& [name, info] : entries) {
        data.push_back(JSON::array({name, JSON::array({info.first, content::hex(info.second)})}));
    }
    return content::hex(content::sha256(data.dump(-1, ' ', true)));
}

void durableTree(const fs::path& root) {
    std::vector<fs::path> directories{root, root.parent_path()};
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_directory()) {
            directories.push_back(entry.path());
        }
    }
    for (auto it = directories.rbegin(); it != directories.rend(); ++it) {
        const auto fd = directoryFD(*it);
        if (fsync(fd) != 0 && errno != EINVAL) {
            localFailure();
        }
    }
}

void exchangeFolders(const fs::path& left, const fs::path& right) {
    if (left.parent_path() != right.parent_path()) {
        localFailure();
    }
#if defined(__APPLE__)
    const auto directory = directoryFD(left.parent_path());
    if (renameatx_np(directory, left.filename().c_str(), directory, right.filename().c_str(),
                     RENAME_SWAP) != 0) {
        localFailure();
    }
    // The exchange already happened; the caller owns verification and rollback.
    (void)fsync(directory);
#else
    throw Error("unsupported_platform", "Epic cloud save exchange requires macOS");
#endif
}
}
