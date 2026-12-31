// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "../../src/Content/BuildPatch.hpp"
#include "../../src/Content/EpicPayload.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>
#include <fstream>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#ifdef __APPLE__
#include "../../../../SessionHost/InstallationLease.h"
#endif

namespace ready::epic::test {
namespace {

template<class T>
void number(std::string& data, T value) {
    for (unsigned byte = 0; byte < sizeof(T); ++byte)
        data += static_cast<char>(value >> (byte * 8));
}

void text(std::string& data, std::string_view value) {
    number(data, static_cast<std::uint32_t>(value.empty() ? 0 : value.size() + 1));
    if (!value.empty()) {
        data += value;
        data += '\0';
    }
}

void binary(std::string& data, const content::SHA1& hash) {
    data.append(reinterpret_cast<const char*>(hash.data()), hash.size());
}

std::string section(std::string_view body) {
    std::string result;
    number(result, static_cast<std::uint32_t>(body.size() + 4));
    result += body;
    return result;
}

void guid(std::string& bytes, std::uint32_t base = 1) {
    for (std::uint32_t value = base; value < base + 4; ++value) number(bytes, value);
}

std::string compressFixture(std::string_view input) {
    auto length = compressBound(input.size());
    std::string output(length, '\0');
    if (compress(reinterpret_cast<Bytef*>(output.data()), &length,
                 reinterpret_cast<const Bytef*>(input.data()), input.size()) != Z_OK)
        throw std::runtime_error("fixture compression");
    output.resize(length);
    return output;
}

std::string fixtureChunk(std::string_view payload, std::uint32_t guidBase) {
    auto compressed = compressFixture(payload);
    std::string chunk;
    number(chunk, std::uint32_t{0xb1fe3aa2});
    number(chunk, std::uint32_t{3});
    number(chunk, std::uint32_t{66});
    number(chunk, static_cast<std::uint32_t>(compressed.size()));
    guid(chunk, guidBase);
    number(chunk, std::uint64_t{0xdeadbeef});
    number(chunk, std::uint8_t{1});
    binary(chunk, content::sha1(payload));
    number(chunk, std::uint8_t{3});
    number(chunk, static_cast<std::uint32_t>(payload.size()));
    return chunk + compressed;
}

struct Fixture {
    std::string payload, chunk, manifest, commonPayload, commonChunk;
    std::map<std::string, std::string> transfers;
    std::vector<std::string> fileOrder;
    explicit Fixture(std::string_view version, char change = 'A', bool includeCommon = false, unsigned additional = 0,
                     std::string_view prereqPath = "Prerequisites/Setup.exe") {
        payload.resize(96, change);
        payload.replace(0, 2, "MZ");
        payload.replace(60, 4, std::string_view("\x40\0\0\0", 4));
        payload.replace(64, 6, std::string_view("PE\0\0\x64\x86", 6));
        payload.replace(86, 4, std::string_view("\x02\0\x0b\x02", 4)); // executable PE32+
        chunk = fixtureChunk(payload, 1);
        if (includeCommon) {
            commonPayload = "unchanged published content";
            commonChunk = fixtureChunk(commonPayload, 5);
        }

        std::string metadata;
        number(metadata, std::uint8_t{1});
        number(metadata, std::uint32_t{18});
        number(metadata, std::uint8_t{0});
        number(metadata, std::uint32_t{0});
        text(metadata, "InternalBuildName");
        text(metadata, version);
        text(metadata, "Binaries/Fixture.exe");
        text(metadata, "\"-safemode\" /test");
        number(metadata, std::uint32_t{1});
        text(metadata, "fixture-prerequisite");
        text(metadata, "Fixture Prerequisite");
        text(metadata, prereqPath);
        text(metadata, "install fixture");
        text(metadata, std::string(version) + " ID");
        std::vector<std::string> contents{payload};
        std::vector<std::string> chunksBytes{chunk};
        std::vector<std::uint32_t> ids{1};
        fileOrder.push_back("Binaries/Fixture.exe");
        if (includeCommon) {
            contents.push_back(commonPayload);
            chunksBytes.push_back(commonChunk);
            ids.push_back(5);
            fileOrder.push_back("Binaries/Common.bin");
        }
        for (unsigned index = 0; index < additional; ++index) {
            auto part = "multichunk fixture " + std::to_string(index);
            auto path = "Binaries/Asset-" + std::to_string(index) + ".bin";
            if (index == 0) {
                path = "Binaries/Helper.EXE";
                part = payload;
                part.replace(68, 2, std::string_view("\x4c\x01", 2)); // i386
                part[89] = '\x01';
            } else if (index == 1) {
                path = "Binaries/Library.exe";
                part = payload;
                part[87] = '\x20'; // IMAGE_FILE_DLL
            } else if (index == 2) {
                path = "Binaries/Data.exe";
            }
            const auto id = 100 + (additional - index) * 4;
            ids.push_back(id);
            contents.push_back(part);
            chunksBytes.push_back(fixtureChunk(part, id));
            fileOrder.push_back(path);
        }
        const auto count = static_cast<std::uint32_t>(contents.size());
        for (std::size_t i = 0; i < ids.size(); ++i) {
            content::Chunk item;
            item.guid = {ids[i], ids[i] + 1, ids[i] + 2, ids[i] + 3};
            item.rollingHash = 0xdeadbeef;
            item.group = 42;
            transfers.emplace(item.path(18), chunksBytes[i]);
        }
        std::string chunks;
        number(chunks, std::uint8_t{0});
        number(chunks, count);
        for (auto id : ids) guid(chunks, id);
        for (std::uint32_t i = 0; i < count; ++i) number(chunks, std::uint64_t{0xdeadbeef});
        for (const auto& data : contents) binary(chunks, content::sha1(data));
        for (std::uint32_t i = 0; i < count; ++i) number(chunks, std::uint8_t{42});
        for (const auto& data : contents) number(chunks, static_cast<std::uint32_t>(data.size()));
        for (const auto& data : chunksBytes) number(chunks, static_cast<std::uint64_t>(data.size()));
        std::string file;
        number(file, std::uint8_t{0});
        number(file, count);
        for (const auto& filename : fileOrder) text(file, filename);
        for (std::uint32_t i = 0; i < count; ++i) text(file, "");
        for (const auto& data : contents) binary(file, content::sha1(data));
        for (std::uint32_t i = 0; i < count; ++i) number(file, std::uint8_t{0});
        for (std::uint32_t i = 0; i < count; ++i) number(file, std::uint32_t{0});
        for (std::uint32_t i = 0; i < count; ++i) {
            number(file, std::uint32_t{1});
            number(file, std::uint32_t{28});
            guid(file, ids[i]);
            number(file, std::uint32_t{0});
            number(file, static_cast<std::uint32_t>(contents[i].size()));
        }
        const auto body = section(metadata) + section(chunks) + section(file) + section(std::string(5, '\0'));
        const auto compressed = compressFixture(body);
        number(manifest, std::uint32_t{0x44bec00c});
        number(manifest, std::uint32_t{41});
        number(manifest, static_cast<std::uint32_t>(body.size()));
        number(manifest, static_cast<std::uint32_t>(compressed.size()));
        binary(manifest, content::sha1(body));
        number(manifest, std::uint8_t{1});
        number(manifest, std::uint32_t{18});
        manifest += compressed;
    }
};

std::string triplets(std::string_view bytes) {
    std::string result;
    for (const unsigned char byte : bytes) {
        result += static_cast<char>('0' + byte / 100);
        result += static_cast<char>('0' + (byte / 10) % 10);
        result += static_cast<char>('0' + byte % 10);
    }
    return result;
}

template<class T>
std::string legacyNumber(T value) {
    std::string bytes;
    number(bytes, value);
    return triplets(bytes);
}

std::string legacyChunkData() {
    std::string payload(1024 * 1024, '\0');
    payload.replace(13, 7, "fixture");
    return payload;
}

JSON legacyManifestFixture() {
    const std::string key = "00000001000000020000000300000004";
    const auto fileHash = content::sha1("fixture");
    const auto data = legacyChunkData();
    const auto sha = content::hex(content::sha1(data));
    const auto size = compressFixture(data).size() + 66;
    std::string guidBytes;
    guid(guidBytes);
    const auto group = crc32(0, reinterpret_cast<const Bytef*>(guidBytes.data()), guidBytes.size()) % 100;
    return {
        {"ManifestFileVersion", legacyNumber(std::uint32_t{13})},
        {"AppID", legacyNumber(std::uint32_t{754})},
        {"AppNameString", "LegacyFixture"},
        {"BuildVersionString", "BuildLegacy"},
        {"LaunchExeString", "Binaries/Legacy.exe"},
        {"LaunchCommand", "-legacy"},
        {"PrereqIds", JSON::array({"legacy-prerequisite"})},
        {"PrereqPath", "Prerequisites/LegacySetup.exe"},
        {"PrereqArgs", "/quiet"},
        {"ChunkFilesizeList", {{key, legacyNumber(static_cast<std::uint64_t>(size))}}},
        {"ChunkHashList", {{key, legacyNumber(std::uint64_t{0xdeadbeef})}}},
        {"ChunkShaList", {{key, sha}}},
        {"DataGroupList", {{key, legacyNumber(static_cast<std::uint8_t>(group))}}},
        {"CustomFields", {{"Example", "value"}}},
        {"FileManifestList", JSON::array({{{"Filename", "Binaries/Legacy.exe"},
            {"FileHash", triplets({reinterpret_cast<const char*>(fileHash.data()), fileHash.size()})},
            {"bIsUnixExecutable", true}, {"InstallTags", JSON::array({"base"})},
            {"FileChunkParts", JSON::array({{
                {"Guid", key}, {"Offset", legacyNumber(std::uint32_t{13})}, {"Size", legacyNumber(std::uint32_t{7})}
            }})}}})}
    };
}

JSON legacyProjection() {
    const auto parsed = content::parseManifest(legacyManifestFixture().dump());
    const auto& file = parsed.files.at(0);
    const auto& chunk = parsed.chunks.begin()->second;
    const auto& part = file.parts.at(0);
    return {{"feature", parsed.feature}, {"app", parsed.appName}, {"version", parsed.buildVersion},
            {"buildID", parsed.buildID}, {"launcher", parsed.launchExecutable}, {"args", parsed.launchCommand},
            {"chunk", {{"guid", chunk.guid}, {"sha", content::hex(chunk.sha)}, {"hash", chunk.rollingHash},
                       {"window", chunk.windowSize}, {"size", chunk.downloadSize}, {"group", chunk.group},
                       {"path", chunk.path(parsed.feature)}}},
            {"file", {{"path", file.path}, {"sha", content::hex(file.sha)}, {"size", file.size},
                      {"flags", file.flags}, {"tags", file.tags}}},
            {"part", {{"guid", part.guid}, {"offset", part.offset}, {"size", part.size}}}};
}

struct Temporary {
    std::filesystem::path path;
    Temporary() {
        auto name = (std::filesystem::temp_directory_path() / "ready-epic-fixture-XXXXXX").string();
        if (!mkdtemp(name.data())) throw std::runtime_error("could not create fixture directory");
        path = std::filesystem::canonical(name);
    }
    ~Temporary() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

void expect(bool pass, const char* message) {
    if (!pass) throw std::runtime_error(message);
}

} // namespace

inline void exercisePayload() {
    Fixture first("01.00", 'A');
    auto parsed = content::parseManifest(first.manifest);
    expect(parsed.files.size() == 1 && parsed.buildVersion == "01.00", "binary BuildPatch fixture");
    expect(parsed.prerequisite.ids == std::vector<std::string>{"fixture-prerequisite"} &&
           parsed.prerequisite.name == "Fixture Prerequisite" &&
           parsed.prerequisite.path == "Prerequisites/Setup.exe" &&
           parsed.prerequisite.arguments == "install fixture", "binary prerequisite metadata retained");
    auto chunk = parsed.chunks.begin()->second;
    expect(chunk.path(parsed.feature) == "ChunksV4/42/00000000DEADBEEF_00000001000000020000000300000004.chunk",
           "Legendary chunk path");
    expect(content::parseChunk(first.chunk, chunk) == first.payload, "binary chunk fixture");
    auto corrupted = first.chunk;
    corrupted.back() ^= 1;
    try {
        content::parseChunk(corrupted, chunk);
        throw std::runtime_error("accepted a corrupted chunk");
    } catch (const Error&) {}
    expect(!content::relativePath("a/../b") && !content::relativePath("a\\b"), "path confinement");

    const auto legacy = legacyManifestFixture();
    const auto legacyPrerequisite = content::parseManifest(legacy.dump()).prerequisite;
    expect(legacyPrerequisite.ids == std::vector<std::string>{"legacy-prerequisite"} &&
           legacyPrerequisite.path == "Prerequisites/LegacySetup.exe" &&
           legacyPrerequisite.arguments == "/quiet", "legacy prerequisite metadata retained");
    const auto view = legacyProjection();
    expect(view["feature"] == 13 && view["file"]["size"] == 7 && view["part"]["offset"] == 13 &&
           view["chunk"]["path"] == "ChunksV3/91/00000000DEADBEEF_00000001000000020000000300000004.chunk",
           "legacy JSON Epic metadata, file and chunk identities");
    for (const auto& bad : {std::string("{\"ChunkShaList\":{},") + legacy.dump().substr(1),
                           [&] {
                               auto copy = legacy;
                               copy["FileManifestList"][0]["FileChunkParts"][0]["Offset"] = "999";
                               return copy.dump();
                           }(),
                           [&] {
                               auto copy = legacy;
                               copy["FileManifestList"][0]["Filename"] = "Binaries/../escape.exe";
                               return copy.dump();
                           }(),
                           [&] {
                               auto copy = legacy;
                               copy["FileManifestList"][0]["FileChunkParts"][0]["Size"] =
                                   legacyNumber(std::uint32_t{1024 * 1024});
                               return copy.dump();
                           }()}) {
        try {
            content::parseManifest(bad);
            throw std::runtime_error("accepted a malformed legacy manifest");
        } catch (const Error&) {}
    }

#ifdef __APPLE__
    Temporary scratch;
    const auto dataRoot = scratch.path / "Data";
    const auto library = scratch.path / "Library";
    const auto target = library / "Game";
    expect(mkdir(dataRoot.c_str(), 0700) == 0 && mkdir(library.c_str(), 0700) == 0 &&
           mkdir(target.c_str(), 0700) == 0, "test filesystem");
    std::string version = "01.00";
    auto* active = &first;
    bool signedChunks = false;
    bool corruptDownload = false;
    bool requestedTicket = false;
    bool cancel = false;
    std::atomic<std::uint64_t> written{};
    std::atomic<unsigned> requests{}, downloads{}, concurrent{}, peak{};
    bool slow = false;
    std::vector<std::string> signedOrder;
    std::function<void()> mutateDuringDownload;
    Transport transport = [&](const HTTPRequest& request) -> HTTPResponse {
        ++requests;
        const auto& url = request.url;
        auto reply = [](const JSON& body) { return HTTPResponse{200, {}, body.dump()}; };
        if (url.find("/assets/Windows?") != url.npos) {
            return reply(JSON::array({{{"appName", "OfflineExample"}, {"buildVersion", version},
                                       {"namespace", "fixture"}, {"catalogItemId", "sample"}}}));
        }
        if (url.find("/assets/v2/platform/") != url.npos) {
            const auto mirrors = JSON::array({
                {{"uri", "https://cdn.epicgamescdn.com/ready-fixture/rejected.manifest"},
                 {"queryParams", JSON::array({{{"name", "k"}, {"value", "token&bad=injected"}}})}},
                {{"uri", "https://cdn.epicgamescdn.com/ready-fixture/main.manifest"},
                 {"queryParams", JSON::array({{{"name", "ticket"}, {"value", "exp=1~acl=/content/*~key=abc%2Fdef"}}})}}
            });
            return reply({{"elements", JSON::array({{{"hash", content::hex(content::sha1(active->manifest))},
                          {"useSignedUrl", signedChunks}, {"manifests", mirrors}}})}});
        }
        if (url.find(".manifest") != url.npos) {
            expect(url.ends_with("/main.manifest?ticket=exp=1~acl=/content/*~key=abc%2Fdef"),
                   "Signed query double encoded or invalid mirror accepted");
            for (const auto& pair : request.headers)
                expect(pair.first != "Authorization", "Bearer was forwarded to a CDN");
            return {200, {}, active->manifest};
        }
        if (url.find("/bulk/items?") != url.npos) {
            return reply({{"sample", {{"id", "sample"}, {"customAttributes", {
                {"OwnershipToken", {{"value", "true"}}}}}}}});
        }
        if (url.ends_with("/assets/v2/ticket")) {
            requestedTicket = true;
            return reply({{"signedTicket", "synthetic-ticket"}});
        }
        if (url.ends_with("/downloadurls")) {
            JSON signedPaths = JSON::object();
            const auto body = JSON::parse(request.body);
            expect(body.at("chunkIds").size() <= 50, "Epic signs no more than 50 chunks per batch");
            for (const auto& name : body.at("chunkIds")) {
                signedOrder.push_back(name.get<std::string>());
                signedPaths[name.get<std::string>()] = "https://fixture.fastly-edge.com/ready-fixture/" + name.get<std::string>();
            }
            return reply(signedPaths);
        }
        if (url.ends_with(".chunk")) {
            ++downloads;
            if (slow) {
                const auto current = ++concurrent;
                auto high = peak.load();
                while (high < current && !peak.compare_exchange_weak(high, current)) {}
                std::this_thread::sleep_for(std::chrono::milliseconds(55));
                --concurrent;
            }
            if (mutateDuringDownload) mutateDuringDownload();
            expect(request.reuseCDNConnection && request.headers.empty(),
                   "Chunk CDN requests must use their anonymous worker transport");
            if (corruptDownload) {
                auto invalid = active->chunk;
                invalid.back() ^= 1;
                return {200, {}, invalid};
            }
            for (const auto& [path, bytes] : active->transfers)
                if (url.ends_with(path)) return {200, {}, bytes};
            return {404, {}, "{}"};
        }
        return {404, {}, "{}"};
    };
    Session session({{"access_token", "fixture-token"}, {"account_id", "1234567890abcdef1234567890abcdef"}}, transport,
                    [&] { return cancel && written > 0; }, [&](auto done, auto, auto) { written = done; });
    JSON options = {{"gameID", "OfflineExample"}, {"platform", "windows"}, {"installDir", target.generic_string()},
                    {"dataRoot", dataRoot.generic_string()}, {"profileID", "11111111-2222-3333-4444-555555555555"},
                    {"metadata", {{"namespace", "fixture"}, {"catalogItemId", "sample"}}}};
    auto pinned = [&](std::string job) {
        const auto plan = runPayload(session, "install_size_plan", options).at("plan");
        auto request = options;
        request.update(plan);
        request["jobID"] = job;
        return request;
    };
    Fixture declaredFile("01.00", 'A', false, 0, "Binaries\\Fixture.exe");
    active = &declaredFile;
    const auto prerequisitePlan = runPayload(session, "install_size_plan", options).at("plan");
    const auto& declaredInfo = prerequisitePlan.at("declaredPrerequisite");
    expect(declaredInfo.at("file").at("path") == "Binaries/Fixture.exe" &&
           declaredInfo.at("file").at("size") == declaredFile.payload.size() &&
           declaredInfo.at("file").at("sha1") == content::hex(content::sha1(declaredFile.payload)),
           "prerequisite file identity comes from the authenticated manifest");
    active = &first;
    auto initial = pinned("11111111-0000-0000-0000-000000000001");
    expect(initial["declaredPrerequisite"]["path"] == "Prerequisites/Setup.exe" &&
           !initial["declaredPrerequisite"].contains("file") &&
           initial["basis"]["dependenciesIncluded"] == false, "plan reports but does not apply the prerequisite");
    auto installed = runPayload(session, "epic_payload_install", initial);
    expect(installed["installedVariant"]["architecture"] == "x86_64", "Windows x64 launch metadata");
    expect(installed["installedVariant"]["arguments"] == JSON::array({"-safemode", "/test"}), "publisher arguments");
    const auto read = [](const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    expect(read(target / "Binaries/Fixture.exe") == first.payload, "published initial content");
    const auto executeBits = [](const std::filesystem::path& path) {
        struct stat st{};
        expect(!lstat(path.c_str(), &st) && S_ISREG(st.st_mode), "expected a regular published file");
        return st.st_mode & 0111;
    };
    expect(executeBits(target / "Binaries/Fixture.exe") == 0100, "Win64 application gets owner execute");

    const auto cache = dataRoot / "Profiles/11111111-2222-3333-4444-555555555555/Stores/epic/Games" /
                       content::hex(content::sha256("OfflineExample")) / "windows";
    const auto originalReceipt = read(cache / "ready-epic-installed.json");
    auto verifyOptions = options;
    verifyOptions["verifyOnly"] = true;
    active = &declaredFile;
    const auto checked = runPayload(session, "epic_import_windows", verifyOptions);
    expect(checked["complete"] == true &&
           checked.at("verifiedPrerequisite").at("path") == "Binaries/Fixture.exe" &&
           checked.at("verifiedPrerequisite").at("size") == declaredFile.payload.size() &&
           checked.at("verifiedPrerequisite").at("sha256") == content::hex(content::sha256(declaredFile.payload)),
           "read-only verification reports the SHA-256 of the installed prerequisite");
    const auto localFile = target / "Binaries/Fixture.exe";
    auto changed = first.payload;
    changed.back() ^= 1;
    std::ofstream(localFile, std::ios::binary).write(changed.data(), changed.size());
    const auto incomplete = runPayload(session, "epic_import_windows", verifyOptions);
    expect(incomplete["complete"] == false && !incomplete.contains("verifiedPrerequisite"),
           "a changed prerequisite has no verified proof");
    std::ofstream(localFile, std::ios::binary).write(first.payload.data(), first.payload.size());
    active = &first;
    expect(read(cache / "ready-epic-installed.json") == originalReceipt, "verification leaves the installation receipt intact");
    expect(std::filesystem::remove(cache / "ready-epic-installed.json"), "model an older Classic registration");
    const JSON oldRegistration = {{"OfflineExample", {{"app_name", "OfflineExample"}, {"platform", "Windows"},
                                  {"install_path", target.generic_string()}, {"version", "01.00"},
                                  {"needs_verification", false}}}};
    std::ofstream(cache / "installed.json") << oldRegistration.dump();
    const auto seeded = runPayload(session, "epic_cache_baseline", options);
    expect(seeded["baselineCached"] == true, "verify and cache an existing Classic import without registration");

    std::ofstream(target / "LocalSave.bin") << "synthetic local save";
    Fixture second("02.00", 'B');
    version = "02.00";
    active = &second;
    signedChunks = true;
    const std::string updateID = "11111111-0000-0000-0000-000000000002";
    auto update = pinned(updateID);
    update["previousVersion"] = "01.00";

    int* readLease = nullptr;
    std::size_t leaseCount = 0;
    expect(ready_installation_read_lease(target.c_str(), (dataRoot / "InstallLocks").c_str(),
                                        &readLease, &leaseCount) == 0, "acquire the Wine installation lease");
    try {
        runPayload(session, "epic_payload_install", update);
        throw std::runtime_error("updated while Wine held an installation lease");
    } catch (const Error& error) {
        expect(error.code == "installation_busy", "deny updates while the game is leased");
    }
    for (std::size_t index = 0; index < leaseCount; ++index) close(readLease[index]);
    std::free(readLease);
    corruptDownload = true;
    try {
        runPayload(session, "epic_payload_install", update);
        throw std::runtime_error("published a corrupted installation");
    } catch (const Error&) {}
    expect(read(target / "Binaries/Fixture.exe") == first.payload, "failed update must preserve the prior build");
    corruptDownload = false;
    written = 0;
    cancel = true;
    try {
        runPayload(session, "epic_payload_install", update);
        throw std::runtime_error("published a cancelled installation");
    } catch (const Error&) {}
    expect(read(target / "Binaries/Fixture.exe") == first.payload, "cancelled update must preserve the prior build");
    cancel = false;
    runPayload(session, "epic_payload_install", update);
    expect(requestedTicket && read(target / "Binaries/Fixture.exe") == second.payload, "signed staged update and resume");
    expect(read(target / "LocalSave.bin") == "synthetic local save", "unchanged local save");
    expect(read(library / (".ready-epic-update-" + updateID) / "Binaries/Fixture.exe") == first.payload,
           "prior build retained after update");
    const auto rechecked = runPayload(session, "epic_payload_install", update);
    expect(rechecked["installedVariant"]["architecture"] == "x86_64", "retry after publication");


    const auto legacyRoot = scratch.path / "ClassicData";
    const auto legacyTarget = library / "ClassicGame";
    const auto legacyCache = legacyRoot / "Profiles/11111111-2222-3333-4444-555555555555/Stores/epic/Games" /
                             content::hex(content::sha256("OfflineExample")) / "windows";
    const auto stores = legacyRoot / "Profiles/11111111-2222-3333-4444-555555555555/Stores";
    for (const auto& dir : {legacyRoot, legacyRoot / "Storage", legacyRoot / "Profiles", stores.parent_path(),
                           stores, stores / "epic", stores / "epic/Games", legacyCache.parent_path(), legacyCache,
                           legacyTarget, legacyTarget / "Binaries"})
        expect(mkdir(dir.c_str(), 0700) == 0, "private Classic recovery test directories");
    Fixture third("03.00", 'C', true);
    std::ofstream(legacyTarget / "Binaries/Fixture.exe", std::ios::binary) << first.payload;
    std::ofstream(legacyTarget / "Binaries/Common.bin", std::ios::binary) << third.commonPayload;
    std::ofstream(legacyTarget / "LocalSave.bin") << "backup-only fixture";
    struct stat dummy; // The registry binds the physical library inode.
    expect(stat(library.c_str(), &dummy) == 0, "Classic storage library identity");
    auto classic = oldRegistration;
    auto& entry = classic["OfflineExample"];
    entry["install_path"] = legacyTarget.generic_string();
    entry["executable"] = "Binaries/Fixture.exe";
    std::ofstream(legacyCache / "installed.json") << classic.dump();
    const auto pin = content::hex(content::sha256(first.payload));
    const auto storageFile = legacyRoot / "Storage/libraries.json";
    const JSON registry = {{"schema", 1}, {"kind", "ready-game-storage-v1"},
        {"libraries", JSON::array({{{"id", "fixture-library"}, {"rootPath", library.generic_string()},
                                   {"rootFileID", static_cast<std::uint64_t>(dummy.st_ino)}, {"isRemoved", false}}})},
        {"installations", JSON::array({{{"id", "fixture-installation"}, {"libraryID", "fixture-library"},
          {"store", "epic"}, {"gameID", "OfflineExample"}, {"platform", "windows"}, {"state", "installed"},
          {"relativePath", "ClassicGame"}, {"launchVariant", {
               {"id", "fixture-variant"}, {"installed", true}, {"platform", "windows"},
               {"executable", (legacyTarget / "Binaries/Fixture.exe").generic_string()},
               {"installationRoot", legacyTarget.generic_string()},
               {"antiCheat", {{"scanComplete", true}, {"protectedBootstrap", true},
                              {"providers", JSON::array({"easyAntiCheat"})},
                              {"linuxX64Launcher", "Binaries/Fixture.exe"}, {"linuxX64LauncherSHA256", pin}}}
          }}}})}};
    std::ofstream(storageFile) << registry.dump();
    active = &third;
    version = "03.00";
    auto request = options;
    request["dataRoot"] = legacyRoot.generic_string();
    request["installDir"] = legacyTarget.generic_string();
    request["previousVersion"] = "01.00";
    const auto expectCode = [&](std::string_view operation, const JSON& arguments, std::string_view code) {
        try {
            runPayload(session, operation, arguments);
            throw std::runtime_error("Classic recovery unexpectedly accepted: " + std::string(code));
        } catch (const Error& error) {
            if (error.code != code) throw std::runtime_error("Classic recovery returned " + error.code + " instead of " + std::string(code));
        }
    };
    expectCode("install_size_plan", request, "epic_baseline_unavailable");
    request["classicRecovery"] = {{"launcherRelativePath", "Binaries/Fixture.exe"}, {"launcherSHA256", pin}};
    expect(mkdir((legacyCache / "manifests").c_str(), 0700) == 0, "synthetic history directory");
    const auto historical = legacyCache / "manifests/OfflineExample_Windows_01.00.manifest";
    std::ofstream(historical) << "corrupt historical manifest";
    expectCode("install_size_plan", request, "epic_recovery_history_present");
    std::filesystem::remove(historical);
    std::filesystem::create_symlink("missing-history", historical);
    expectCode("install_size_plan", request, "epic_recovery_history_present");
    std::filesystem::remove(historical);
    auto wrong = request;
    wrong["classicRecovery"]["launcherSHA256"] = content::hex(content::sha256("another digest"));
    expectCode("install_size_plan", wrong, "epic_recovery_unverified_launcher");
    auto wrongPath = request;
    wrongPath["classicRecovery"]["launcherRelativePath"] = "Fixture.exe";
    expectCode("install_size_plan", wrongPath, "epic_recovery_unverified_launcher");
    auto wrongEdition = request;
    wrongEdition["previousVersion"] = "different registered build";
    expectCode("install_size_plan", wrongEdition, "epic_recovery_unverified_launcher");
    const auto networkBeforePlan = downloads.load();
    const auto reviewed = runPayload(session, "install_size_plan", request).at("plan");
    const auto& preview = reviewed.at("classicRecovery");
    expect(preview["matchedFiles"] == 1 && preview["differentFiles"] == 1 && preview["missingFiles"] == 0 &&
           preview["requiredChunks"] == 1 && preview["requiredChunkBytes"] == third.chunk.size() &&
           reviewed["downloadBytes"] == third.chunk.size() && preview["reusedInstalledBytes"] == third.commonPayload.size() &&
           preview["reusedStagingBytes"].get<std::uint64_t>() >= third.commonPayload.size() &&
           preview["backupOnlyFiles"] == 1 && preview["backupOnlyBytes"] == std::string_view("backup-only fixture").size(),
           "recovery computes local reuse and the needed CDN chunk");
    expect(preview["differences"][0]["path"] == "Binaries/Fixture.exe", "recovery identifies the changed launcher");
    expect(downloads == networkBeforePlan && read(legacyTarget / "Binaries/Fixture.exe") == first.payload &&
           !std::filesystem::exists(legacyCache / "ready-epic-installed.json"), "recovery analysis makes no install or receipt changes");
    auto approved = request;
    approved.update(reviewed);
    approved["reservedBytes"] = reviewed["requiredBytes"];
    const std::string recoveryID = "11111111-0000-0000-0000-000000000003";
    approved["jobID"] = recoveryID;
    auto unconfirmed = approved;
    unconfirmed["classicRecovery"].erase("installationFingerprint");
    expectCode("epic_payload_install", unconfirmed, "invalid_request");
    auto otherAccount = approved;
    otherAccount["accountDigest"] = content::hex(content::sha256("different fixture account"));
    expectCode("epic_payload_install", otherAccount, "authentication_required");
    expect(ready_installation_read_lease(legacyTarget.c_str(), (legacyRoot / "InstallLocks").c_str(),
                                        &readLease, &leaseCount) == 0, "Classic game read lease");
    expectCode("epic_payload_install", approved, "installation_busy");
    for (std::size_t index = 0; index < leaseCount; ++index) close(readLease[index]);
    std::free(readLease);
    std::ofstream(legacyTarget / "LocalSave.bin", std::ios::app) << " before staging";
    expectCode("epic_payload_install", approved, "epic_local_changes");
    const auto afterChange = runPayload(session, "install_size_plan", request).at("plan");
    approved.update(afterChange);
    mutateDuringDownload = [&] { std::ofstream(legacyTarget / "LocalSave.bin", std::ios::app) << " during staging"; };
    expectCode("epic_payload_install", approved, "epic_local_changes");
    mutateDuringDownload = {};
    expect(read(legacyTarget / "Binaries/Fixture.exe") == first.payload &&
           read(legacyTarget / "LocalSave.bin").ends_with(" during staging"),
           "concurrent local changes stay in the original installation");
    const auto finalPlan = runPayload(session, "install_size_plan", request).at("plan");
    approved.update(finalPlan);
    approved["jobID"] = "11111111-0000-0000-0000-000000000004";
    const auto beforeCopy = downloads.load();
    runPayload(session, "epic_payload_install", approved);
    const auto backup = library / ".ready-epic-update-11111111-0000-0000-0000-000000000004";
    expect(downloads == beforeCopy + 1 && read(legacyTarget / "Binaries/Fixture.exe") == third.payload &&
           read(legacyTarget / "Binaries/Common.bin") == third.commonPayload && !std::filesystem::exists(legacyTarget / "LocalSave.bin"),
           "recovery publishes only current verified content and copies a matching file");
    expect(read(backup / "Binaries/Fixture.exe") == first.payload &&
           read(backup / "LocalSave.bin").ends_with(" during staging"), "recovery retains an intact original backup");
    expect(executeBits(legacyTarget / "Binaries/Fixture.exe") == 0100 &&
           executeBits(legacyTarget / "Binaries/Common.bin") == 0 &&
           executeBits(backup / "Binaries/Fixture.exe") == 0, "execution permission is confined to verified staging");


    // Delay each simulated CDN GET. A request batch intentionally uses GUIDs
    // whose numeric order differs from file order.
    const auto publishRoot = scratch.path / "PublishData";
    expect(mkdir(publishRoot.c_str(), 0700) == 0, "private publication fixture root");
    const auto inode = [](const std::filesystem::path& path) {
        struct stat info{};
        expect(lstat(path.c_str(), &info) == 0, "publication fixture inode");
        return JSON::array({static_cast<std::uint64_t>(static_cast<unsigned int>(info.st_dev)),
                           static_cast<std::uint64_t>(info.st_ino)});
    };
    const auto treeFingerprint = [](const std::filesystem::path& root) {
        std::map<std::string, std::filesystem::path> paths{{".", root}};
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
            paths.emplace(entry.path().lexically_relative(root).generic_string(), entry.path());
        std::string proof = "{}\n";
        for (const auto& [relative, path] : paths) {
            struct stat info{};
            expect(lstat(path.c_str(), &info) == 0, "publication fixture tree identity");
            const bool movingRoot = relative == ".";
            proof += JSON::array({relative, info.st_dev, info.st_ino, info.st_mode, info.st_nlink, info.st_uid,
                movingRoot ? 0 : info.st_size, movingRoot ? 0 : info.st_mtimespec.tv_sec,
                movingRoot ? 0 : info.st_mtimespec.tv_nsec, movingRoot ? 0 : info.st_ctimespec.tv_sec,
                movingRoot ? 0 : info.st_ctimespec.tv_nsec}).dump() + "\n";
        }
        return content::hex(content::sha256(proof));
    };
    const auto nativeRecoveryFixture = [&](unsigned phase, bool atomic) {
        const auto tail = "11111111-2222-3333-4444-66666666666" + std::to_string(phase);
        const auto target = library / ("Publication-" + std::to_string(phase));
        const auto staged = library / (".ready-epic-update-" + tail);
        const auto transit = library / (".ready-epic-displaced-" + tail);
        const auto profile = publishRoot / "Profiles" / tail;
        const auto cache = profile / "Stores/epic/Games" / content::hex(content::sha256("OfflineExample")) / "windows";
        std::filesystem::create_directories(cache);
        for (auto component = cache; component != publishRoot; component = component.parent_path())
            chmod(component.c_str(), 0700);
        std::ofstream(cache / "operation.lock");
        chmod((cache / "operation.lock").c_str(), 0600);
        std::filesystem::create_directories(target / "Binaries");
        std::filesystem::create_directories(staged / "Binaries");
        std::ofstream(target / "Binaries/Fixture.exe", std::ios::binary) << first.payload;
        std::ofstream(staged / "Binaries/Fixture.exe", std::ios::binary) << second.payload;
        const auto digest = content::hex(content::sha256(session.accountID()));
        const auto manifestDigest = content::hex(content::sha256(second.manifest));
        std::ofstream(cache / ("ready-manifest-" + manifestDigest), std::ios::binary) << second.manifest;
        const JSON installed = {{"app_name", "OfflineExample"}, {"platform", "Windows"},
            {"buildVersion", "02.00"}, {"install_path", target.generic_string()}, {"manifestSHA256", manifestDigest},
            {"accountDigest", digest}, {"needs_verification", false}, {"executable", "Binaries/Fixture.exe"},
            {"launcherSHA256", content::hex(content::sha256(second.payload))}};
        const JSON result = {{"installedVariant", {{"installed", true}, {"installationRoot", target.generic_string()}}}};
        JSON pending = {{"jobID", tail}, {"accountDigest", digest}, {"original", inode(target)},
            {"replacement", inode(staged)}, {"parentIdentity", inode(library)}, {"method", atomic ? "swap" : "exclusive"},
            {"record", installed}, {"result", result}};
        if (!atomic && phase != 7) {
            pending["originalTree"] = treeFingerprint(target);
            pending["replacementTree"] = treeFingerprint(staged);
        }
        const auto marker = cache / "ready-epic-pending.json";
        std::ofstream(marker) << pending.dump();
        chmod(marker.c_str(), 0600);

        if (atomic) {
            if (renamex_np(target.c_str(), staged.c_str(), RENAME_SWAP)) {
                expect(errno == ENOTSUP || errno == EOPNOTSUPP, "the native swap probe may fail only on unsupported volumes");
                return;
            }
        } else {
            if (phase >= 1) expect(renamex_np(target.c_str(), transit.c_str(), RENAME_EXCL) == 0, "fixture displacement");
            if ((phase >= 2 && phase <= 3) || phase == 6)
                expect(renamex_np(staged.c_str(), target.c_str(), RENAME_EXCL) == 0, "fixture promotion");
            if (phase == 3) expect(renamex_np(transit.c_str(), staged.c_str(), RENAME_EXCL) == 0, "fixture archive");
            if (phase == 4) {
                std::filesystem::create_directory(target);
                std::ofstream(target / "foreign-file") << "untouched unrelated data";
            }
        }
        auto request = options;
        request.update({{"profileID", tail}, {"jobID", tail}, {"installDir", target.generic_string()},
                        {"dataRoot", publishRoot.generic_string()}, {"accountDigest", digest},
                        {"manifestSHA256", manifestDigest}, {"buildVersion", "02.00"}});
        const auto before = requests.load();
        if (phase == 1) {
            auto wrong = request;
            wrong["accountDigest"] = std::string(64, '0');
            expectCode("epic_payload_install", wrong, "authentication_required");
            expect(!std::filesystem::exists(target) && std::filesystem::exists(transit), "foreign account must not recover");
        }
        if (phase == 2) {
            int* readers = nullptr;
            std::size_t readerCount = 0;
            expect(ready_installation_read_lease(target.c_str(), (publishRoot / "InstallLocks").c_str(),
                                                &readers, &readerCount) == 0, "reader of the promoted directory");
            expectCode("epic_payload_install", request, "installation_busy");
            expect(read(target / "Binaries/Fixture.exe") == second.payload && std::filesystem::exists(transit),
                   "recovery must leave the leased directory unchanged");
            for (std::size_t index = 0; index < readerCount; ++index) close(readers[index]);
            std::free(readers);
        }
        if (phase == 6) {
            std::ofstream(target / "Binaries/Fixture.exe", std::ios::app | std::ios::binary) << "tampered";
            expectCode("epic_payload_install", request, "epic_local_changes");
            expect(requests == before && read(target / "Binaries/Fixture.exe") == first.payload &&
                   read(staged / "Binaries/Fixture.exe").ends_with("tampered") &&
                   !std::filesystem::exists(marker) && !std::filesystem::exists(transit),
                   "tampered staging during interruption rolls back to the original without data loss");
            return;
        }
        if (phase == 4) {
            expectCode("epic_payload_install", request, "epic_update_conflict");
            expect(requests == before && read(target / "foreign-file") == "untouched unrelated data" &&
                   read(transit / "Binaries/Fixture.exe") == first.payload && std::filesystem::exists(marker),
                   "recovery must preserve a name occupied by another process, the displaced original and the journal");
            return;
        }
        expect(runPayload(session, "epic_payload_install", request) == result &&
               !std::filesystem::exists(marker) && !std::filesystem::exists(transit) &&
               requests == before && read(staged / "Binaries/Fixture.exe") == first.payload &&
               read(target / "Binaries/Fixture.exe") == second.payload &&
               JSON::parse(read(cache / "ready-epic-installed.json")) == installed,
               "recover staged publication before manifest/CDN and preserve the original");
    };
    for (unsigned phase = 0; phase <= 4; ++phase) nativeRecoveryFixture(phase, false);
    nativeRecoveryFixture(5, true);
    nativeRecoveryFixture(6, false);
    nativeRecoveryFixture(7, false);
    if (std::getenv("READY_EPIC_FIXTURE_PUBLICATION_ONLY")) return;

    Fixture parallelBuild("04.00", 'D', false, 15);
    active = &parallelBuild;
    version = "04.00";
    auto parallelOptions = options;
    parallelOptions["profileID"] = "11111111-2222-3333-4444-666666666666";
    const auto wireTest = [&](std::string name, std::string job, unsigned workers, bool signRequests) {
        const auto destination = library / name;
        expect(mkdir(destination.c_str(), 0700) == 0, "parallel fixture destination");
        parallelOptions["installDir"] = destination.generic_string();
        parallelOptions["profileID"] = job;
        signedChunks = signRequests;
        signedOrder.clear();
        slow = true;
        peak.store(0);
        const auto offset = downloads.load();
        auto request = parallelOptions;
        request.update(runPayload(session, "install_size_plan", request).at("plan"));
        request["jobID"] = job;
        request["chunkWorkers"] = workers;
        const auto start = std::chrono::steady_clock::now();
        runPayload(session, "epic_payload_install", request);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        expect(downloads.load() - offset == parallelBuild.transfers.size(), "prefetch must issue only needed chunk GETs");
        expect(read(destination / "Binaries/Asset-14.bin") == "multichunk fixture 14", "ordered parallel publication");
        expect(executeBits(destination / "Binaries/Helper.EXE") == 0100 &&
               executeBits(destination / "Binaries/Library.exe") == 0 &&
               executeBits(destination / "Binaries/Data.exe") == 0,
               "only PE programs get owner execution permission, regardless of filename case");
        expect(peak.load() >= (workers == 1 ? 1 : 3) && peak.load() <= workers,
               "CDN concurrency must match the configured bounded pool");
        if (signRequests) {
            const auto manifest = content::parseManifest(parallelBuild.manifest);
            std::vector<std::string> paths;
            for (const auto& file : manifest.files)
                for (const auto& part : file.parts) paths.push_back(manifest.chunks.at(part.guid).path(manifest.feature));
            expect(paths == signedOrder, "Epic chunk tickets must follow write demand order");
        }
        slow = false;
        return elapsed;
    };
    const auto serial = wireTest("Serial", "11111111-0000-0000-0000-000000000005", 1, false);
    const auto parallel = wireTest("Parallel", "11111111-0000-0000-0000-000000000006", 8, true);
    const auto anonymous = wireTest("Anonymous", "11111111-0000-0000-0000-000000000007", 8, false);
    expect(std::max(parallel, anonymous) + std::chrono::milliseconds(150) < serial,
           "signed and unsigned prefetch must reduce time under simulated CDN latency");
    std::cout << "Simulated CDN latency, sequential " << std::chrono::duration_cast<std::chrono::milliseconds>(serial).count()
              << " ms, signed parallel " << std::chrono::duration_cast<std::chrono::milliseconds>(parallel).count()
              << " ms, unsigned parallel " << std::chrono::duration_cast<std::chrono::milliseconds>(anonymous).count() << " ms\n";
#endif
}
}
