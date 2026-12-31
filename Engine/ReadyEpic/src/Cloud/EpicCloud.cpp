// SPDX-License-Identifier: GPL-3.0-only
// Service contract and save packaging behavior reference: Legendary 0.20.43,
// legendary/api/egs.py and legendary/utils/savegame_helper.py (GPL-3.0).
#include "EpicCloud.hpp"

#include "CloudFiles.hpp"
#include "Content/EpicContent.hpp"
#include "SaveFormat.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <fnmatch.h>
#include <optional>
#include <random>
#include <set>

namespace ready::epic {
namespace {
using namespace cloud;
using namespace content;

constexpr std::size_t saveManifestLimit = 8 * 1024 * 1024;
constexpr std::size_t saveChunkLimit = 8 * 1024 * 1024;
constexpr std::size_t chunkWindow = 1024 * 1024;
constexpr std::size_t batchLimit = 64;
constexpr char storageURL[] =
    "https://datastorage-public-service-liveegs.live.use1a.on.epicgames.com/api/v1/access/egstore/savesync/";
constexpr char catalogURL[] =
    "https://catalog-public-service-prod06.ol.epicgames.com/catalog/api/shared/namespace/";
constexpr char timeFormat[] = "%Y.%m.%d-%H.%M.%S";

[[noreturn]] void reject(std::string code, std::string message) {
    throw Error(std::move(code), std::move(message));
}

const JSON& field(const JSON& object, std::string_view key) {
    static const JSON missing;
    if (object.is_object()) {
        const auto it = object.find(key);
        if (it != object.end()) {
            return *it;
        }
    }
    return missing;
}

bool identifier(std::string_view value, std::size_t maximum) {
    return !value.empty() && value.size() <= maximum &&
        std::all_of(value.begin(), value.end(), [](unsigned char ch) {
            return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
        });
}

std::string relativeCloudName(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    if (!safePathName(path)) {
        reject("cloud_unsafe_path", "Epic returned an unsafe save path");
    }
    return path;
}

std::vector<std::string> patterns(std::string value) {
    std::vector<std::string> result;
    std::replace(value.begin(), value.end(), '\\', '/');
    std::string_view rest(value);
    while (!rest.empty()) {
        const auto delimiter = rest.find(',');
        auto pattern = rest.substr(0, delimiter);
        const auto first = pattern.find_first_not_of(" \t\r\n");
        if (first != pattern.npos) {
            result.emplace_back(pattern.substr(first, pattern.find_last_not_of(" \t\r\n") - first + 1));
        }
        if (delimiter == rest.npos) {
            break;
        }
        rest.remove_prefix(delimiter + 1);
    }
    return result;
}

bool matches(std::string_view path, const std::vector<std::string>& criteria) {
    const std::string terminated(path);
    return std::any_of(criteria.begin(), criteria.end(), [&](const std::string& pattern) {
        return (pattern.ends_with('/') && path.starts_with(pattern)) || path.ends_with(pattern) ||
            fnmatch(pattern.c_str(), terminated.c_str(), 0) == 0;
    });
}

std::optional<std::time_t> manifestTime(std::string_view name) {
    constexpr std::string_view prefix = "manifests/";
    constexpr std::string_view suffix = ".manifest";
    if (!name.starts_with(prefix) || !name.ends_with(suffix) ||
        name.size() != prefix.size() + 19 + suffix.size()) {
        return std::nullopt;
    }
    const std::string text(name.substr(prefix.size(), 19));
    std::tm parsed{};
    const auto* end = strptime(text.c_str(), timeFormat, &parsed);
    if (!end || *end) {
        return std::nullopt;
    }
    return timegm(&parsed);
}

std::optional<std::time_t> isoTime(const std::string& text) {
    std::tm parsed{};
    const auto* end = strptime(text.c_str(), "%Y-%m-%dT%H:%M:%S", &parsed);
    if (!end) {
        return std::nullopt;
    }
    if (*end == '.') {
        do {
            ++end;
        } while (*end >= '0' && *end <= '9');
    }
    const auto utc = timegm(&parsed);
    if (*end == '\0' || (*end == 'Z' && end[1] == '\0')) {
        return utc;
    }
    if ((*end != '+' && *end != '-') || std::char_traits<char>::length(end) != 6 || end[3] != ':' ||
        !std::all_of(end + 1, end + 3, [](char ch) { return ch >= '0' && ch <= '9'; }) ||
        !std::all_of(end + 4, end + 6, [](char ch) { return ch >= '0' && ch <= '9'; })) {
        return std::nullopt;
    }
    const int hours = (end[1] - '0') * 10 + (end[2] - '0');
    const int minutes = (end[4] - '0') * 10 + (end[5] - '0');
    if (hours > 23 || minutes > 59) {
        return std::nullopt;
    }
    return utc + (*end == '+' ? -1 : 1) * (hours * 3600 + minutes * 60);
}

std::string revisionTime(std::time_t date) {
    std::tm value{};
    std::array<char, 32> name{};
    if (!gmtime_r(&date, &value) || !strftime(name.data(), name.size(), timeFormat, &value)) {
        reject("cloud_invalid_response", "Could not name the Epic save revision");
    }
    return name.data();
}

Entries manifestEntries(const Manifest& manifest, const Filter& filter) {
    Entries entries;
    std::set<std::string> names;
    std::uint64_t total = 0;
    if (manifest.files.size() > entryLimit) {
        reject("cloud_file_too_large", "Epic save contains too many files");
    }
    for (const auto& file : manifest.files) {
        const auto name = relativeCloudName(file.path);
        if (!file.symlink.empty() || !names.insert(foldedPath(name)).second) {
            reject("cloud_unsafe_path", "Epic save contains unsafe or ambiguous paths");
        }
        if (filter(name)) {
            if (file.size > saveLimit - total) {
                reject("cloud_file_too_large", "Epic save exceeds the size limit");
            }
            total += file.size;
            entries.emplace(name, std::pair{file.size, file.sha});
        }
    }
    return entries;
}

struct Remote {
    JSON revision = nullptr;
    Manifest manifest;
    Entries entries;
};

struct CloudService {
    Session& session;
    std::string account;
    std::string app;
    Filter filter;

    std::string baseURL() const {
        return std::string(storageURL) + urlEncode(account) + '/' + urlEncode(app) + '/';
    }

    std::map<std::string, std::string> scoped(const JSON& entries) const {
        if (!entries.is_object() || entries.size() > entryLimit) {
            reject("cloud_invalid_response", "Epic returned an invalid save listing");
        }
        std::map<std::string, std::string> result;
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            const auto part = it.key().find('/');
            if (part == it.key().npos) {
                continue;
            }
            const auto suffix = std::string_view(it.key()).substr(part + 1);
            const auto prefix = account + '/' + app + '/';
            if (!suffix.starts_with(prefix)) {
                continue;
            }
            const auto name = std::string(suffix.substr(prefix.size()));
            if (!safePathName(name) || !result.emplace(name, it.key()).second) {
                reject("cloud_invalid_response", "Epic returned an invalid save listing");
            }
        }
        return result;
    }

    JSON list(std::string_view suffix = {}, const std::vector<std::string>& names = {}) {
        const auto url = baseURL() + std::string(suffix);
        const auto result = names.empty() ? session.authenticatedJSON("GET", url) :
            session.authenticatedJSON("POST", url, {{"Content-Type", "application/json"}},
                JSON{{"files", names}}.dump());
        const auto& files = field(result, "files");
        if (!files.is_object() || files.size() > entryLimit) {
            reject("cloud_invalid_response", "Epic returned an invalid save listing");
        }
        return files;
    }

    std::string readLink(const JSON& item, std::size_t limit) {
        const auto link = stringField(item, "readLink");
        if (link.empty()) {
            reject("cloud_invalid_response", "Epic did not return a signed download URL");
        }
        auto response = session.trustedTransfer({"GET", link, {}, {}, limit});
        if (response.status != 200) {
            reject("cloud_transfer_failed", "The Epic save download failed");
        }
        return std::move(response.body);
    }

    void writeLink(const JSON& item, std::string data) {
        const auto link = stringField(item, "writeLink");
        if (link.empty()) {
            reject("cloud_invalid_response", "Epic did not return a signed upload URL");
        }
        const auto response = session.trustedTransfer({"PUT", link, {}, std::move(data), 65536});
        if (response.status != 200 && response.status != 201 && response.status != 204) {
            reject("cloud_transfer_failed", "The Epic save upload failed");
        }
    }

    Remote latest() {
        const auto files = list("manifests/");
        const auto names = scoped(files);
        std::optional<std::pair<std::time_t, std::string>> latest;
        std::string key;
        for (const auto& [name, candidate] : names) {
            const auto time = manifestTime(name);
            if (!time) {
                continue;
            }
            const auto modified = stringField(field(files, candidate), "lastModified");
            const auto recorded = modified.empty() ? time : isoTime(modified);
            if (!recorded) {
                reject("cloud_invalid_response", "Epic returned an invalid save revision");
            }
            const auto rank = std::pair{*recorded, name};
            if (!latest || rank > *latest) {
                latest = rank;
                key = candidate;
            }
        }
        if (!latest) {
            if (!files.empty()) {
                reject("cloud_invalid_response", "Epic did not return a revision for this account and title");
            }
            return {};
        }
        const auto bytes = readLink(field(files, key), saveManifestLimit);
        if (bytes.size() < 41) {
            reject("cloud_integrity", "Epic returned a truncated save manifest");
        }
        std::uint32_t decodedSize = 0;
        for (int index = 0; index < 4; ++index) {
            decodedSize |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[8 + index])) << (8 * index);
        }
        if (decodedSize > saveManifestLimit) {
            reject("cloud_file_too_large", "Epic save manifest exceeds the size limit");
        }
        auto manifest = parseManifest(bytes, true);
        auto entries = manifestEntries(manifest, filter);
        return {JSON::array({key, hex(sha256(bytes))}), std::move(manifest), std::move(entries)};
    }

    void verify(const JSON& revision) {
        if (latest().revision != revision) {
            reject("cloud_version_changed", "The Epic save revision changed during the operation");
        }
    }

    const JSON& fileLink(const JSON& all, const std::map<std::string, std::string>& names,
                         const std::string& name) {
        const auto found = names.find(name);
        return field(all, found == names.end() ? name : found->second);
    }

    void download(const Manifest& manifest, const Entries& selected, const fs::path& destination,
                  const fs::path& work) {
        std::map<std::string, const Chunk*> wanted;
        std::uint64_t window = 0;
        for (const auto& item : manifest.files) {
            if (!selected.contains(relativeCloudName(item.path))) {
                continue;
            }
            for (const auto& part : item.parts) {
                const auto found = manifest.chunks.find(part.guid);
                if (found == manifest.chunks.end() || found->second.downloadSize > saveChunkLimit ||
                    found->second.windowSize > saveChunkLimit) {
                    reject("cloud_integrity", "The Epic save is missing a required chunk");
                }
                const auto& info = found->second;
                if (wanted.emplace(info.path(manifest.feature), &info).second) {
                    window += info.windowSize;
                    if (window > saveLimit * 2 || wanted.size() > entryLimit) {
                        reject("cloud_file_too_large", "Epic save chunks exceed the size limit");
                    }
                }
            }
        }
        Folder scratch(work);
        std::map<Guid, std::string> chunks;
        for (auto it = wanted.begin(); it != wanted.end();) {
            std::vector<std::string> group;
            for (; it != wanted.end() && group.size() < batchLimit; ++it) {
                group.push_back(it->first);
            }
            const auto links = list({}, group);
            const auto names = scoped(links);
            for (const auto& name : group) {
                const auto& info = *wanted.at(name);
                auto bytes = parseChunk(readLink(fileLink(links, names, name), saveChunkLimit), info);
                auto filename = std::to_string(chunks.size());
                writeNewFile(scratch.path() / filename, bytes);
                chunks.emplace(info.guid, std::move(filename));
            }
        }

        Guid previous{};
        std::string chunk;
        for (const auto& item : manifest.files) {
            session.checkCancelled();
            const auto name = relativeCloudName(item.path);
            const auto entry = selected.find(name);
            if (entry == selected.end()) {
                continue;
            }
            std::string contents;
            contents.reserve(item.size);
            for (const auto& part : item.parts) {
                if (previous != part.guid || chunk.empty()) {
                    chunk = readStableFile(scratch.path(), chunks.at(part.guid), saveChunkLimit);
                    previous = part.guid;
                }
                if (part.offset > chunk.size() || part.size > chunk.size() - part.offset ||
                    part.size > item.size - contents.size()) {
                    reject("cloud_integrity", "Epic save contains an invalid chunk range");
                }
                contents.append(chunk, part.offset, part.size);
            }
            if (contents.size() != entry->second.first || sha1(contents) != entry->second.second) {
                reject("cloud_integrity", "Epic save content failed verification");
            }
            const auto target = destination / name;
            fs::create_directories(target.parent_path());
            writeNewFile(target, contents);
        }
    }

    void upload(const fs::path& root, const Entries& local, const JSON& revision,
                const fs::path& work, const std::map<std::string, std::string>& folders) {
        auto timestamp = std::time(nullptr);
        if (!revision.is_null()) {
            const auto key = revision.at(0).get<std::string>();
            const auto delimiter = key.rfind("/manifests/");
            const auto previous = delimiter == key.npos ? std::nullopt :
                manifestTime(std::string_view(key).substr(delimiter + 1));
            if (!previous || *previous > timestamp + 300) {
                reject("cloud_version_changed", "Epic returned an unexpected save revision timestamp");
            }
            timestamp = std::max(timestamp, *previous + 1);
        }
        Session& client = session;
        Folder scratch(work);
        Manifest manifest;
        manifest.feature = 18;
        manifest.appName = app + account;
        manifest.buildVersion = revisionTime(timestamp);
        manifest.custom = folders;
        std::map<std::string, std::string> packages;
        std::string buffered;
        Guid id{};
        const auto finish = [&] {
            auto& descriptor = manifest.chunks[id];
            descriptor.guid = id;
            const auto bytes = writeChunk(std::move(buffered), descriptor);
            const auto filename = std::to_string(packages.size());
            writeNewFile(scratch.path() / filename, bytes);
            packages.emplace(descriptor.path(manifest.feature), filename);
            buffered.clear();
            id = {};
        };
        std::random_device random;
        for (const auto& [name, metadata] : local) {
            client.checkCancelled();
            const auto data = readStableFile(root, name, metadata.first);
            if (data.size() != metadata.first || sha1(data) != metadata.second) {
                reject("cloud_version_changed", "The local Epic save changed during the operation");
            }
            File file;
            file.path = name;
            file.sha = metadata.second;
            file.size = metadata.first;
            for (std::size_t offset = 0; offset < data.size();) {
                if (id == Guid{}) {
                    do {
                        for (auto& component : id) {
                            component = random();
                        }
                    } while (id == Guid{} || manifest.chunks.contains(id));
                }
                const auto length = std::min(data.size() - offset, chunkWindow - buffered.size());
                file.parts.push_back({id, static_cast<std::uint32_t>(buffered.size()),
                                     static_cast<std::uint32_t>(length)});
                buffered.append(data, offset, length);
                offset += length;
                if (buffered.size() == chunkWindow) {
                    finish();
                }
            }
            manifest.files.push_back(std::move(file));
        }
        if (!buffered.empty()) {
            finish();
        }
        const auto bytes = writeManifest(manifest);
        if (bytes.size() > saveManifestLimit) {
            reject("cloud_file_too_large", "Epic save manifest exceeds the size limit");
        }

        for (auto it = packages.begin(); it != packages.end();) {
            std::vector<std::string> batch;
            for (; it != packages.end() && batch.size() < batchLimit; ++it) {
                batch.push_back(it->first);
            }
            const auto links = list({}, batch);
            const auto names = scoped(links);
            for (const auto& name : batch) {
                writeLink(fileLink(links, names, name),
                          readStableFile(scratch.path(), packages.at(name), saveChunkLimit));
            }
        }
        verify(revision);
        if (scan(root, filter, client).entries != local) {
            reject("cloud_version_changed", "The local Epic save changed during the upload");
        }
        const auto name = "manifests/" + manifest.buildVersion + ".manifest";
        const auto links = list({}, {name});
        const auto names = scoped(links);
        writeLink(fileLink(links, names, name), bytes);
    }
};

bool sameRoot(Stamp lhs, Stamp rhs) {
    // Renaming the directory legitimately changes its ctime.
    lhs.changed = rhs.changed;
    lhs.changedNanos = rhs.changedNanos;
    return lhs == rhs;
}

void publishDownload(CloudService& service, const Remote& remote, const fs::path& root,
                     const fs::path& work, const Entries& previous) {
    Folder download(work);
    service.download(remote.manifest, remote.entries, download.path(), work);
    Folder stage(root.parent_path());
    const auto before = scan(root, service.filter, service.session, stage.path());
    if (before.entries != previous) {
        reject("cloud_version_changed", "The local Epic save changed before restoration");
    }

    if (!previous.empty()) {
        Folder backup(work, true);
        for (const auto& [name, metadata] : previous) {
            const auto target = backup.path() / name;
            fs::create_directories(target.parent_path());
            const auto data = readStableFile(stage.path(), name, metadata.first);
            writeNewFile(target, data);
            fs::remove(stage.path() / name);
        }
        durableTree(backup.path());
        backup.preserve();
    }
    for (const auto& [name, metadata] : remote.entries) {
        const auto target = stage.path() / name;
        fs::create_directories(target.parent_path());
        writeNewFile(target, readStableFile(download.path(), name, metadata.first));
    }
    fs::permissions(stage.path(), static_cast<fs::perms>(before.root.mode & 0777));
    const auto projected = scan(stage.path(), service.filter, service.session);
    if (projected.entries != remote.entries) {
        reject("cloud_integrity", "The Epic save staged for restoration failed verification");
    }
    durableTree(stage.path());
    service.verify(remote.revision);
    const auto current = scan(root, service.filter, service.session);
    if (current.stamps != before.stamps || current.root != before.root || current.entries != before.entries) {
        reject("cloud_version_changed", "The local Epic save changed before restoration");
    }
    service.session.checkCancelled();
    exchangeFolders(stage.path(), root);
    // Once exchanged, cancellation must preserve both trees until verified.
    stage.preserve();
    const auto displaced = scan(stage.path(), service.filter, service.session, {}, false);
    if (displaced.stamps != before.stamps || !sameRoot(displaced.root, before.root) ||
        displaced.entries != before.entries) {
        const auto active = scan(root, service.filter, service.session, {}, false);
        if (active.stamps == projected.stamps && sameRoot(active.root, projected.root)) {
            exchangeFolders(stage.path(), root);
            fs::remove_all(stage.path());
        }
        reject("cloud_version_changed", "The local Epic save changed during restoration");
    }
    fs::remove_all(stage.path());
}

JSON publisherSettings(Session& session, const std::string& title, const std::string& platform) {
    std::optional<std::pair<std::string, std::string>> found;
    for (const auto& asset : fetchAssets(session, platform)) {
        if (stringField(asset, "appName") != title) {
            continue;
        }
        const auto space = stringField(asset, "namespace");
        const auto item = stringField(asset, "catalogItemId");
        if (!identifier(space, 256) || !identifier(item, 256) || space == "ue" ||
            (found && *found != std::pair{space, item})) {
            reject("cloud_invalid_response", "Epic returned conflicting save settings for this title");
        }
        found = std::pair{space, item};
    }
    if (!found) {
        return nullptr;
    }
    const auto& [space, item] = *found;
    const auto result = session.authenticatedJSON("GET", std::string(catalogURL) + urlEncode(space) +
        "/bulk/items?id=" + urlEncode(item) + "&includeDLCDetails=true&includeMainGameDetails=true&country=US&locale=en");
    return field(field(result, item), "customAttributes");
}

JSON sync(Session& session, std::string_view operation, const JSON& options) {
    const auto account = stringField(options, "account");
    const auto profile = stringField(options, "profileID");
    const auto game = stringField(options, "gameID");
    const auto edition = stringField(options, "platform");
    if (session.accountID() != account) {
        reject("cloud_account_changed", "The Epic save account changed");
    }
    if (!identifier(game, 128) || !isProfileID(profile)) {
        reject("invalid_game_id", "Invalid Epic save title or profile");
    }
    if (edition != "windows" && edition != "macOS") {
        reject("invalid_platform", "Invalid Epic save edition");
    }
    const fs::path state = stringField(options, "stateRoot");
    const auto root = validateRoot(stringField(options, "directory"), state);
    const auto platform = edition == "macOS" ? "Mac" : "Windows";
    const auto attributes = publisherSettings(session, game, platform);
    const auto attribute = [&](std::string_view key) { return stringField(field(attributes, key), "value"); };
    auto win = attribute("CloudSaveFolder");
    auto mac = attribute("CloudSaveFolder_MAC");
    if ((edition == "macOS" ? mac : win).empty()) {
        return {{"status", "unsupported"}};
    }
    CloudService service{session, account, game,
        [includes = patterns(attribute("CloudIncludeList")), excludes = patterns(attribute("CloudExcludeList"))]
        (std::string_view path) {
            const auto name = path.substr(path.find_last_of('/') + 1);
            return name != ".DS_Store" && !name.starts_with("._") &&
                (includes.empty() || matches(path, includes)) && !matches(path, excludes);
        }
    };

    std::optional<Lock> accountLock;
    std::optional<Lock> directoryLock;
    fs::path work;
    if (operation == "epic_cloud_apply") {
        // The remote title and the local folder may each be shared across profiles.
        accountLock.emplace(privateFolders(state, {"Backups", "EpicCloud", ".AccountLocks", account, game}));
        directoryLock.emplace(privateFolders(state, {"Backups", "EpicCloud", ".DirectoryLocks",
                                                    hex(sha256(foldedPath(root.string())))}));
        work = privateFolders(state, {"Backups", "EpicCloud", foldedPath(profile), account, game});
    }
    const auto remote = service.latest();
    const auto local = scan(root, service.filter, session).entries;
    const JSON snapshot = {{"local", fingerprint(local)}, {"remote", fingerprint(remote.entries)},
                           {"revision", remote.revision}};
    if (operation == "epic_cloud_check") {
        auto value = snapshot;
        value["status"] = "ready";
        return value;
    }
    if (field(options, "snapshot") != snapshot) {
        reject("cloud_version_changed", "An Epic save changed after it was checked");
    }
    const auto action = stringField(options, "action");
    if (action == "download" && !remote.entries.empty()) {
        publishDownload(service, remote, root, work, local);
        return {{"status", "synced"}, {"digest", snapshot.at("remote")}};
    }
    if (action == "upload" && !local.empty()) {
        if (!remote.revision.is_null()) {
            const auto saved = manifestEntries(remote.manifest, [](std::string_view) { return true; });
            if (!saved.empty()) {
                Folder backup(work, true);
                service.download(remote.manifest, saved, backup.path(), work);
                durableTree(backup.path());
                backup.preserve();
            }
        }
        service.verify(remote.revision);
        std::map<std::string, std::string> folders{{"CloudSaveFolder", std::move(win)}};
        if (!mac.empty()) {
            folders["CloudSaveFolder_MAC"] = std::move(mac);
        }
        service.upload(root, local, remote.revision, work, folders);
        if (service.latest().entries != local) {
            reject("cloud_upload_unconfirmed", "Epic did not confirm the uploaded save revision");
        }
        return {{"status", "synced"}, {"digest", snapshot.at("local")}};
    }
    reject("cloud_invalid_response", "The selected Epic save operation is unavailable");
}
}

bool isCloudOperation(std::string_view operation) {
    return operation == "epic_cloud_check" || operation == "epic_cloud_apply";
}

JSON runCloud(Session& session, std::string_view operation, const JSON& options) {
    try {
        return {{"cloud", sync(session, operation, options)}};
    } catch (const std::filesystem::filesystem_error&) {
        throw Error("cloud_local_file", "Could not access the Epic save directory");
    }
}
}
