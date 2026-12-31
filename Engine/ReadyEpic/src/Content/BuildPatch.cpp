// SPDX-License-Identifier: GPL-3.0-only
// BuildPatch format interoperability reference: Legendary 0.20.43, GPL-3.0.
// https://github.com/Heroic-Games-Launcher/legendary/tree/0.20.43/legendary/models
#include "BuildPatch.hpp"
#include "../Core/Session.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <set>
#include <span>
#include <type_traits>
#include <zlib.h>

#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/evp.h>
#endif

namespace ready::epic::content {
namespace {

[[noreturn]] void malformed() {
    throw Error("invalid_buildpatch", "Epic BuildPatch data is invalid or unsupported");
}

[[noreturn]] void encrypted() {
    throw Error("encrypted_buildpatch", "Encrypted Epic BuildPatch content is unavailable");
}

template<class T>
void littleEndian(std::string& output, T value) {
    for (unsigned i = 0; i < sizeof(T); ++i) output.push_back(static_cast<char>(value >> (i * 8)));
}

void appendUTF8(std::string& output, std::uint32_t scalar) {
    if (scalar < 0x80) {
        output.push_back(static_cast<char>(scalar));
    } else if (scalar < 0x800) {
        output.push_back(static_cast<char>(0xc0 | (scalar >> 6)));
        output.push_back(static_cast<char>(0x80 | (scalar & 0x3f)));
    } else if (scalar < 0x10000) {
        output.push_back(static_cast<char>(0xe0 | (scalar >> 12)));
        output.push_back(static_cast<char>(0x80 | ((scalar >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (scalar & 0x3f)));
    } else {
        output.push_back(static_cast<char>(0xf0 | (scalar >> 18)));
        output.push_back(static_cast<char>(0x80 | ((scalar >> 12) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | ((scalar >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (scalar & 0x3f)));
    }
}

class Reader {
public:
    explicit Reader(std::string_view bytes) : bytes_(bytes) {}

    std::string_view take(std::size_t count) {
        if (count > bytes_.size()) malformed();
        const auto result = bytes_.substr(0, count);
        bytes_.remove_prefix(count);
        return result;
    }

    template<class T>
    T integer() {
        static_assert(std::is_unsigned_v<T>);
        T result = 0;
        const auto bytes = take(sizeof(T));
        for (std::size_t i = 0; i < bytes.size(); ++i)
            result |= static_cast<T>(static_cast<unsigned char>(bytes[i])) << (8 * i);
        return result;
    }

    std::uint8_t u8() { return integer<std::uint8_t>(); }
    std::uint32_t u32() { return integer<std::uint32_t>(); }
    std::uint64_t u64() { return integer<std::uint64_t>(); }

    Guid guid() { return {u32(), u32(), u32(), u32()}; }

    template<std::size_t Size>
    std::array<unsigned char, Size> digest() {
        std::array<unsigned char, Size> array{};
        const auto source = take(Size);
        std::memcpy(array.data(), source.data(), Size);
        return array;
    }

    Reader section(std::size_t minimum) {
        const auto length = u32();
        if (length < minimum || length < 4) malformed();
        return Reader(take(length - 4));
    }

    std::uint32_t count(std::size_t maximum, std::size_t minimumElementSize) {
        const auto length = u32();
        if (length > maximum || (minimumElementSize && length > remaining() / minimumElementSize))
            malformed();
        return length;
    }

    std::string fstring() {
        const auto length = std::bit_cast<std::int32_t>(u32());
        if (!length) return {};
        if (length > 65536 || length < -65536) malformed();
        if (length > 0) {
            const auto plain = take(static_cast<std::size_t>(length));
            if (plain.back() || std::any_of(plain.begin(), plain.end() - 1, [](unsigned char ch) {
                    return ch == 0 || ch > 0x7f;
                })) malformed();
            return std::string(plain.substr(0, plain.size() - 1));
        }

        Reader unicode(take(static_cast<std::size_t>(-length) * 2));
        std::string result;
        while (unicode.remaining() > 2) {
            auto scalar = static_cast<std::uint32_t>(unicode.integer<std::uint16_t>());
            if (scalar >= 0xd800 && scalar <= 0xdbff) {
                if (unicode.remaining() <= 2) malformed();
                const auto second = unicode.integer<std::uint16_t>();
                if (second < 0xdc00 || second > 0xdfff) malformed();
                scalar = 0x10000 + ((scalar - 0xd800) << 10) + (second - 0xdc00);
            } else if (!scalar || (scalar >= 0xdc00 && scalar <= 0xdfff)) {
                malformed();
            }
            appendUTF8(result, scalar);
        }
        if (unicode.integer<std::uint16_t>() != 0) malformed();
        return result;
    }

    std::size_t remaining() const { return bytes_.size(); }
    void end() const { if (!bytes_.empty()) malformed(); }

private:
    std::string_view bytes_;
};

std::string inflateExact(std::string_view bytes, std::size_t uncompressed, std::size_t limit) {
    if (!uncompressed || uncompressed > limit || bytes.empty() || bytes.size() > limit) malformed();
    z_stream stream{};
    if (inflateInit(&stream) != Z_OK) malformed();
    std::string output(uncompressed, '\0');
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(bytes.data()));
    stream.avail_in = static_cast<uInt>(bytes.size());
    stream.next_out = reinterpret_cast<Bytef*>(output.data());
    stream.avail_out = static_cast<uInt>(output.size());
    const auto status = inflate(&stream, Z_FINISH);
    const auto valid = status == Z_STREAM_END && stream.total_in == bytes.size() &&
                       stream.total_out == output.size();
    inflateEnd(&stream);
    if (!valid) malformed();
    return output;
}

std::string base64URL(std::string_view bytes) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    std::uint32_t bits = 0;
    unsigned available = 0;
    for (const unsigned char byte : bytes) {
        bits = (bits << 8) | byte;
        available += 8;
        while (available >= 6) {
            available -= 6;
            out += alphabet[(bits >> available) & 63];
        }
    }
    if (available) out += alphabet[(bits << (6 - available)) & 63];
    return out;
}

std::string legacyBuildID(const Manifest& manifest, std::uint32_t appID) {
    std::string identity;
    littleEndian(identity, appID);
    identity += manifest.appName + manifest.buildVersion + manifest.launchExecutable + manifest.launchCommand;
    const auto digest = sha1(identity);
    return base64URL({reinterpret_cast<const char*>(digest.data()), digest.size()});
}

const JSON& jsonField(const JSON& object, std::string_view key) {
    if (!object.is_object()) malformed();
    static const JSON missing;
    const auto it = object.find(std::string(key));
    return it == object.end() ? missing : *it;
}

std::string jsonString(const JSON& object, std::string_view key, std::size_t maximum = 65536) {
    const auto& field = jsonField(object, key);
    if (field.is_null()) return {};
    if (!field.is_string()) malformed();
    auto text = field.get<std::string>();
    if (text.size() > maximum || text.find('\0') != text.npos) malformed();
    return text;
}

bool jsonFlag(const JSON& object, std::string_view key) {
    const auto& value = jsonField(object, key);
    if (value.is_null()) return false;
    if (!value.is_boolean()) malformed();
    return value.get<bool>();
}

template<std::size_t Size>
std::array<unsigned char, Size> decimalBytes(const JSON& blob) {
    if (!blob.is_string()) malformed();
    const auto& text = blob.get_ref<const std::string&>();
    if (text.empty() || text.size() % 3 || text.size() / 3 > Size) malformed();
    std::array<unsigned char, Size> bytes{};
    for (std::size_t i = 0; i < text.size(); i += 3) {
        unsigned value = 0;
        for (const auto digit : std::string_view(text).substr(i, 3)) {
            if (digit < '0' || digit > '9') malformed();
            value = value * 10 + digit - '0';
        }
        if (value > 255) malformed();
        bytes[i / 3] = static_cast<unsigned char>(value);
    }
    return bytes;
}

template<class T>
T legacyInteger(const JSON& blob) {
    const auto bytes = decimalBytes<sizeof(T)>(blob);
    T value = 0;
    for (std::size_t i = 0; i < bytes.size(); ++i)
        value |= static_cast<T>(bytes[i]) << (8 * i);
    return value;
}

template<std::size_t Size>
std::array<unsigned char, Size> parseHex(std::string_view text) {
    if (text.size() != Size * 2) malformed();
    const auto digit = [](char ch) -> unsigned {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        malformed();
    };
    std::array<unsigned char, Size> bytes{};
    for (std::size_t i = 0; i < Size; ++i)
        bytes[i] = static_cast<unsigned char>((digit(text[i * 2]) << 4) | digit(text[i * 2 + 1]));
    return bytes;
}

Guid legacyGuid(std::string_view hex) {
    const auto bytes = parseHex<16>(hex);
    Guid guid{};
    for (std::size_t i = 0; i < bytes.size(); ++i)
        guid[i / 4] = (guid[i / 4] << 8) | bytes[i];
    return guid;
}

void checkSegment(const Manifest& manifest, const Part& segment) {
    const auto found = manifest.chunks.find(segment.guid);
    if (found == manifest.chunks.end() || !segment.size || segment.offset >= found->second.windowSize ||
        segment.size > found->second.windowSize - segment.offset) malformed();
}

void checkFileHierarchy(const Manifest& manifest, const std::set<std::string_view>& names) {
    for (const auto& file : manifest.files) {
        auto sep = file.path.find('/');
        while (sep != std::string::npos) {
            if (names.contains(std::string_view(file.path).substr(0, sep))) malformed();
            sep = file.path.find('/', sep + 1);
        }
    }
}

JSON parseLegacyJSON(std::string_view raw) {
    std::vector<std::set<std::string>> keys;
    const auto uniqueKeys = [&keys](int depth, JSON::parse_event_t event, JSON& value) {
        if (depth > 32) malformed();
        if (event == JSON::parse_event_t::object_start) keys.emplace_back();
        if (event == JSON::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
            malformed();
        if (event == JSON::parse_event_t::object_end) keys.pop_back();
        return true;
    };
    try {
        return JSON::parse(raw, uniqueKeys);
    } catch (const JSON::exception&) {
        malformed();
    }
}

Manifest parseLegacyManifest(std::string_view bytes, bool normalizeWindowsPaths) {
    // Legendary 0.20.43 models/json_manifest.py, GPL-3.0. Decimals encode
    // individual little-endian bytes. GUID components use big-endian hex.
    const auto json = parseLegacyJSON(bytes);
    Manifest manifest;
    const auto& version = jsonField(json, "ManifestFileVersion");
    manifest.feature = version.is_null() ? 13 : legacyInteger<std::uint32_t>(version);
    if (jsonFlag(json, "bIsEncrypted") || !jsonField(json, "EncryptedData").is_null()) encrypted();
    if (manifest.feature >= 22 || jsonFlag(json, "bIsFileData")) malformed();
    const auto& appID = jsonField(json, "AppID");
    manifest.appName = jsonString(json, "AppNameString");
    manifest.buildVersion = jsonString(json, "BuildVersionString");
    manifest.launchExecutable = jsonString(json, "LaunchExeString");
    manifest.launchCommand = jsonString(json, "LaunchCommand");
    const auto& prereqIDs = jsonField(json, "PrereqIds");
    if (!prereqIDs.is_null()) {
        if (!prereqIDs.is_array() || prereqIDs.size() > 1024) malformed();
        for (const auto& value : prereqIDs) {
            if (!value.is_string() || value.get_ref<const std::string&>().size() > 65536) malformed();
            manifest.prerequisite.ids.push_back(value.get<std::string>());
        }
    }
    manifest.prerequisite.name = jsonString(json, "PrereqName");
    manifest.prerequisite.path = jsonString(json, "PrereqPath");
    manifest.prerequisite.arguments = jsonString(json, "PrereqArgs");
    manifest.buildID = legacyBuildID(manifest, appID.is_null() ? 0 : legacyInteger<std::uint32_t>(appID));

    const auto& sizes = jsonField(json, "ChunkFilesizeList");
    const auto& rollingHashes = jsonField(json, "ChunkHashList");
    const auto& shas = jsonField(json, "ChunkShaList");
    const auto& groups = jsonField(json, "DataGroupList");
    if (!sizes.is_object() || sizes.size() > 500000 || !rollingHashes.is_object() ||
        !shas.is_object() || !groups.is_object() || sizes.size() != rollingHashes.size() ||
        sizes.size() != shas.size() || sizes.size() != groups.size()) malformed();
    for (const auto& [key, size] : sizes.items()) {
        Chunk chunk;
        chunk.guid = legacyGuid(key);
        chunk.windowSize = 1024 * 1024;
        chunk.downloadSize = legacyInteger<std::uint64_t>(size);
        chunk.rollingHash = legacyInteger<std::uint64_t>(jsonField(rollingHashes, key));
        chunk.sha = parseHex<20>(jsonString(shas, key, 40));
        chunk.group = legacyInteger<std::uint8_t>(jsonField(groups, key));
        if (chunk.group >= 100 || !chunk.downloadSize || chunk.downloadSize > chunkLimit ||
            chunk.sha == SHA1{} || !manifest.chunks.emplace(chunk.guid, chunk).second) malformed();
    }

    const auto& files = jsonField(json, "FileManifestList");
    if (!files.is_array() || files.size() > 400000) malformed();
    manifest.files.reserve(files.size());
    std::set<std::string_view> names;
    for (const auto& record : files) {
        File file;
        file.path = jsonString(record, "Filename", 4096);
        if (normalizeWindowsPaths) std::replace(file.path.begin(), file.path.end(), '\\', '/');
        if (!relativePath(file.path) || !jsonString(record, "SymlinkTarget").empty() ||
            jsonFlag(record, "bIsSymlink")) malformed();
        file.sha = decimalBytes<20>(jsonField(record, "FileHash"));
        if (jsonFlag(record, "bIsReadOnly")) file.flags |= 1;
        if (jsonFlag(record, "bIsCompressed")) file.flags |= 2;
        if (jsonFlag(record, "bIsUnixExecutable")) file.flags |= 4;
        const auto& tags = jsonField(record, "InstallTags");
        if (!tags.is_null() && (!tags.is_array() || tags.size() > 1024)) malformed();
        for (const auto& tag : tags) {
            if (!tag.is_string() || tag.get_ref<const std::string&>().size() > 65536) malformed();
            file.tags.push_back(tag.get<std::string>());
        }
        const auto& segments = jsonField(record, "FileChunkParts");
        if (!segments.is_array() || segments.size() > 1000000) malformed();
        file.parts.reserve(segments.size());
        for (const auto& recordPart : segments) {
            Part part{legacyGuid(jsonString(recordPart, "Guid", 32)),
                      legacyInteger<std::uint32_t>(jsonField(recordPart, "Offset")),
                      legacyInteger<std::uint32_t>(jsonField(recordPart, "Size"))};
            checkSegment(manifest, part);
            file.size += part.size;
            file.parts.push_back(part);
        }
        manifest.files.push_back(std::move(file));
        if (!names.insert(manifest.files.back().path).second) malformed();
    }
    checkFileHierarchy(manifest, names);

    const auto& custom = jsonField(json, "CustomFields");
    if (!custom.is_null() && (!custom.is_object() || custom.size() > 4096)) malformed();
    for (const auto& [key, value] : custom.items()) {
        if (key.size() > 65536 || !value.is_string() || value.get_ref<const std::string&>().size() > 65536)
            malformed();
        manifest.custom.emplace(key, value.get<std::string>());
    }
    return manifest;
}

void parseMetadata(Reader& input, Manifest& manifest) {
    auto part = input.section(14);
    const auto version = part.u8();
    manifest.feature = part.u32();
    const auto fileData = part.u8();
    const auto appID = part.u32();
    if (version > 2 || manifest.feature > 24 || fileData) malformed();
    manifest.appName = part.fstring();
    manifest.buildVersion = part.fstring();
    manifest.launchExecutable = part.fstring();
    manifest.launchCommand = part.fstring();
    const auto prerequisites = part.count(1024, 4);
    manifest.prerequisite.ids.reserve(prerequisites);
    for (std::uint32_t i = 0; i < prerequisites; ++i)
        manifest.prerequisite.ids.push_back(part.fstring());
    manifest.prerequisite.name = part.fstring();
    manifest.prerequisite.path = part.fstring();
    manifest.prerequisite.arguments = part.fstring();
    if (version >= 1) manifest.buildID = part.fstring();
    if (version >= 2) {
        part.fstring();
        part.fstring();
    }
    part.end();
    if (manifest.buildID.empty()) manifest.buildID = legacyBuildID(manifest, appID);
}

void parseChunks(Reader& input, Manifest& manifest) {
    auto part = input.section(9);
    const auto version = part.u8();
    if (version > 1) malformed();
    const auto count = part.count(500000, manifest.feature >= 22 ? 93 : 57);
    std::vector<Chunk> chunks(count);
    for (auto& chunk : chunks) chunk.guid = part.guid();
    for (auto& chunk : chunks) chunk.rollingHash = part.u64();
    for (auto& chunk : chunks) chunk.sha = part.digest<20>();
    for (auto& chunk : chunks) chunk.group = part.u8();
    for (auto& chunk : chunks) chunk.windowSize = part.u32();
    for (auto& chunk : chunks) chunk.downloadSize = part.u64();
    if (manifest.feature >= 22) {
        for (auto& chunk : chunks) chunk.secretGuid = part.guid();
        for (std::size_t index = 0; index < chunks.size(); ++index) {
            if (part.u32() > chunkLimit) malformed();
        }
        for (const auto& chunk : chunks) {
            const auto tag = part.digest<16>();
            if (chunk.secretGuid != Guid{} || tag != std::array<unsigned char, 16>{}) encrypted();
        }
    }
    part.end();

    for (auto& chunk : chunks) {
        if (chunk.group >= 100 || !chunk.windowSize || chunk.windowSize > chunkLimit ||
            !chunk.downloadSize || chunk.downloadSize > chunkLimit || chunk.sha == SHA1{} ||
            !manifest.chunks.emplace(chunk.guid, chunk).second) malformed();
    }
}

void parseFiles(Reader& input, Manifest& manifest, bool normalizeWindowsPaths) {
    auto part = input.section(9);
    const auto format = part.u8();
    if (format > 2) malformed();
    const auto count = part.count(400000, 37);
    manifest.files.resize(count);
    std::set<std::string_view> names;
    for (auto& file : manifest.files) {
        file.path = part.fstring();
        if (normalizeWindowsPaths) {
            std::replace(file.path.begin(), file.path.end(), '\\', '/');
        }
        if (!relativePath(file.path) || !names.insert(file.path).second) malformed();
    }
    for (auto& file : manifest.files) file.symlink = part.fstring();
    for (auto& file : manifest.files) file.sha = part.digest<20>();
    for (auto& file : manifest.files) file.flags = part.u8();
    for (auto& file : manifest.files) {
        const auto tags = part.count(1024, 4);
        for (std::uint32_t i = 0; i < tags; ++i) file.tags.push_back(part.fstring());
    }
    for (auto& file : manifest.files) {
        const auto parts = part.count(1000000, 28);
        file.parts.reserve(parts);
        for (std::uint32_t i = 0; i < parts; ++i) {
            auto record = part.section(28);
            Part segment{record.guid(), record.u32(), record.u32()};
            record.end();
            checkSegment(manifest, segment);
            file.size += segment.size;
            file.parts.push_back(segment);
        }
    }
    if (format >= 1) {
        for (std::uint32_t i = 0; i < count; ++i) if (part.u32()) part.take(16);
        for (std::uint32_t i = 0; i < count; ++i) part.fstring();
    }
    if (format >= 2) {
        for (auto& file : manifest.files) file.sha256 = part.digest<32>();
    }
    part.end();

    checkFileHierarchy(manifest, names);
}

void parseCustom(Reader& input, Manifest& manifest) {
    auto part = input.section(9);
    if (part.u8() > 1) malformed();
    const auto count = part.count(4096, 8);
    std::vector<std::string> keys(count);
    for (auto& key : keys) key = part.fstring();
    for (const auto& key : keys) {
        if (!manifest.custom.emplace(key, part.fstring()).second) malformed();
    }
    part.end();
}

} // namespace

SHA1 sha1(std::string_view bytes) {
    SHA1 result{};
#ifdef __APPLE__
    if (bytes.size() > std::numeric_limits<CC_LONG>::max()) malformed();
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CC_SHA1(bytes.data(), static_cast<CC_LONG>(bytes.size()), result.data());
#pragma clang diagnostic pop
#else
    if (!EVP_Digest(bytes.data(), bytes.size(), result.data(), nullptr, EVP_sha1(), nullptr)) malformed();
#endif
    return result;
}

SHA256 sha256(std::string_view bytes) {
    SHA256 result{};
#ifdef __APPLE__
    if (bytes.size() > std::numeric_limits<CC_LONG>::max()) malformed();
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), result.data());
#else
    if (!EVP_Digest(bytes.data(), bytes.size(), result.data(), nullptr, EVP_sha256(), nullptr)) malformed();
#endif
    return result;
}

std::string hex(std::string_view bytes) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const unsigned char byte : bytes) {
        out += digits[byte >> 4];
        out += digits[byte & 15];
    }
    return out;
}

bool relativePath(std::string_view name) {
    if (name.empty() || name.size() > 4096 || name.front() == '/' ||
        std::any_of(name.begin(), name.end(), [](unsigned char ch) {
            return ch < 0x20 || ch == 0x7f || ch == ':' || ch == '\\';
        })) return false;
    for (;;) {
        const auto delimiter = name.find('/');
        const auto part = name.substr(0, delimiter);
        if (part.empty() || part == "." || part == ".." || part.size() > 255) return false;
        if (delimiter == std::string_view::npos) return true;
        name.remove_prefix(delimiter + 1);
    }
}

Manifest parseManifest(std::string_view bytes, bool normalizeWindowsPaths) {
    if (bytes.size() > manifestLimit) malformed();
    const auto first = bytes.find_first_not_of(" \t\r\n");
    if (first != bytes.npos && bytes[first] == '{') return parseLegacyManifest(bytes, normalizeWindowsPaths);
    Reader input(bytes);
    if (input.u32() != 0x44bec00c) malformed();
    const auto headerSize = input.u32();
    const auto uncompressed = input.u32();
    const auto compressed = input.u32();
    const auto hash = input.digest<20>();
    const auto stored = input.u8();
    const auto version = input.u32();
    const unsigned minimumHeader = version >= 22 ? 73 : 41;
    if (version > 24 || headerSize < minimumHeader || headerSize > bytes.size() ||
        compressed != bytes.size() - headerSize || !uncompressed || uncompressed > manifestLimit ||
        (stored & ~3)) malformed();
    if (stored & 2) encrypted();
    const auto payload = bytes.substr(headerSize);
    const auto inflated = (stored & 1) ? inflateExact(payload, uncompressed, manifestLimit) : std::string{};
    const std::string_view decoded = (stored & 1) ? std::string_view(inflated) : payload;
    if (decoded.size() != uncompressed || sha1(decoded) != hash) malformed();

    Reader sections(decoded);
    Manifest manifest;
    parseMetadata(sections, manifest);
    parseChunks(sections, manifest);
    parseFiles(sections, manifest, normalizeWindowsPaths);
    parseCustom(sections, manifest);
    if (manifest.feature >= 22 && sections.remaining()) {
        auto encryptedSection = sections.section(9);
        encryptedSection.take(encryptedSection.remaining()); // No encrypted sections are used without the header flag.
    }
    sections.end();
    return manifest;
}

std::string Chunk::path(std::uint32_t feature) const {
    const std::string folder = feature >= 22 ? "ChunksV5" : feature >= 15 ? "ChunksV4" :
                               feature >= 6 ? "ChunksV3" : feature >= 3 ? "ChunksV2" : "Chunks";
    const auto groupName = (group < 10 ? "0" : "") + std::to_string(group);
    if (feature >= 22) {
        std::string secret, digest, identifier;
        for (const auto field : secretGuid) littleEndian(secret, field);
        littleEndian(digest, rollingHash);
        for (const auto field : guid) littleEndian(identifier, field);
        return folder + "/" + base64URL(secret) + "/" + groupName + "/" +
               base64URL(digest) + "_" + base64URL(identifier) + ".chunk";
    }

    constexpr std::string_view digits = "0123456789ABCDEF";
    auto appendHex = [digits](std::string& output, std::uint64_t n, unsigned count) {
        while (count) output += digits[(n >> (--count * 4)) & 15];
    };
    std::string output = folder + "/" + groupName + "/";
    appendHex(output, rollingHash, 16);
    output += '_';
    for (const auto field : guid) appendHex(output, field, 8);
    return output + ".chunk";
}

std::string parseChunk(std::string_view bytes, const Chunk& expected) {
    if (bytes.size() > chunkLimit || bytes.size() != expected.downloadSize) malformed();
    Reader reader(bytes);
    if (reader.u32() != 0xb1fe3aa2) malformed();
    const auto version = reader.u32();
    const auto headerSize = reader.u32();
    const auto compressed = reader.u32();
    const auto guid = reader.guid();
    const auto rollingHash = reader.u64();
    const auto stored = reader.u8();
    if (!version || version > 4 || guid != expected.guid || rollingHash != expected.rollingHash ||
        headerSize > bytes.size() || compressed != bytes.size() - headerSize || (stored & ~3)) malformed();
    if (stored & 2) encrypted();
    if (version >= 2) {
        const auto digest = reader.digest<20>();
        const auto type = reader.u8();
        if ((type & ~3) || ((type & 2) && digest != expected.sha)) malformed();
    }
    const auto window = version >= 3 ? reader.u32() : 1024 * 1024;
    if (version >= 4) {
        if (reader.guid() != Guid{} || reader.digest<16>() != std::array<unsigned char, 16>{}) encrypted();
    }
    if (reader.remaining() != compressed || window != expected.windowSize || !window || window > chunkLimit)
        malformed();
    const auto raw = reader.take(compressed);
    auto decoded = (stored & 1) ? inflateExact(raw, window, chunkLimit) : std::string(raw);
    if (decoded.size() != window || sha1(decoded) != expected.sha) malformed();
    return decoded;
}

} // namespace ready::epic::content
