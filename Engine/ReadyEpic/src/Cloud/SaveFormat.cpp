// SPDX-License-Identifier: GPL-3.0-only
// Format reference: Legendary 0.20.43, legendary/models/{chunk,manifest}.py,
// legendary/utils/{rolling_hash,savegame_helper}.py (GPL-3.0).
#include "SaveFormat.hpp"

#include "Core/Session.hpp"

#include <algorithm>
#include <bit>
#include <string>
#include <zlib.h>

namespace ready::epic::cloud {
namespace {
constexpr std::uint32_t feature = 18;
constexpr std::uint32_t chunkSize = 1024 * 1024;

void number(std::string& output, std::uint64_t value, unsigned width = 4) {
    for (unsigned index = 0; index < width; ++index) {
        output += static_cast<char>(value >> (index * 8));
    }
}

template<std::size_t Size>
void digest(std::string& output, const std::array<unsigned char, Size>& value) {
    output.append(reinterpret_cast<const char*>(value.data()), value.size());
}

void guid(std::string& output, const content::Guid& value) {
    for (auto component : value) {
        number(output, component);
    }
}

void section(std::string& output, std::string_view data) {
    number(output, data.size() + 4);
    output.append(data);
}

void fstring(std::string& output, std::string_view value) {
    if (value.empty()) {
        number(output, 0);
        return;
    }
    const auto ascii = std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return ch != 0 && ch < 128;
    });
    if (ascii) {
        number(output, value.size() + 1);
        output.append(value);
        output += '\0';
        return;
    }

    std::string utf16;
    for (std::size_t read = 0; read < value.size();) {
        const auto first = static_cast<unsigned char>(value[read++]);
        unsigned width = first < 0x80 ? 1 : first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
        std::uint32_t point = first & (std::array<unsigned, 4>{0x7f, 0x1f, 0x0f, 0x07}[width - 1]);
        if (width > 1 && (first < 0xc2 || first > 0xf4 || read + width - 1 > value.size())) {
            throw Error("cloud_unsafe_path", "Cloud save contains an invalid name");
        }
        for (unsigned index = 1; index < width; ++index) {
            const auto part = static_cast<unsigned char>(value[read++]);
            if ((part & 0xc0) != 0x80) {
                throw Error("cloud_unsafe_path", "Cloud save contains an invalid name");
            }
            point = (point << 6) | (part & 0x3f);
        }
        if (point == 0 || point > 0x10ffff || (point >= 0xd800 && point <= 0xdfff) ||
            point < std::array<unsigned, 4>{0, 0x80, 0x800, 0x10000}[width - 1]) {
            throw Error("cloud_unsafe_path", "Cloud save contains an invalid name");
        }
        if (point > 0xffff) {
            point -= 0x10000;
            number(utf16, 0xd800 | (point >> 10), 2);
            number(utf16, 0xdc00 | (point & 0x3ff), 2);
        } else {
            number(utf16, point, 2);
        }
    }
    number(output, static_cast<std::uint32_t>(-static_cast<std::int32_t>(utf16.size() / 2 + 1)));
    output += utf16;
    number(output, 0, 2);
}

std::string packed(std::string_view plain) {
    auto length = compressBound(plain.size());
    std::string result(length, '\0');
    if (compress2(reinterpret_cast<Bytef*>(result.data()), &length,
                  reinterpret_cast<const Bytef*>(plain.data()), plain.size(), Z_DEFAULT_COMPRESSION) != Z_OK) {
        throw Error("cloud_integrity", "Could not compress the Epic save");
    }
    result.resize(length);
    return result;
}

std::uint64_t rollingHash(std::string_view data) {
    static const auto table = [] {
        std::array<std::uint64_t, 256> values{};
        for (std::uint64_t index = 0; index < values.size(); ++index) {
            auto value = index;
            for (int bit = 0; bit < 8; ++bit) {
                value = (value >> 1) ^ ((value & 1) ? 0xC96C5795D7870F42ULL : 0ULL);
            }
            values[index] = value;
        }
        return values;
    }();
    std::uint64_t hash = 0;
    for (const unsigned char byte : data) {
        hash = std::rotl(hash, 1) ^ table[byte];
    }
    return hash;
}
}

std::string writeChunk(std::string bytes, content::Chunk& descriptor) {
    if (bytes.empty() || bytes.size() > chunkSize || descriptor.guid == content::Guid{}) {
        throw Error("cloud_integrity", "Invalid Epic save chunk");
    }
    bytes.resize(chunkSize, '\0');
    const auto compressed = packed(bytes);
    descriptor.rollingHash = rollingHash(bytes);
    descriptor.sha = content::sha1(bytes);
    descriptor.windowSize = chunkSize;
    descriptor.downloadSize = 66 + compressed.size();
    std::string encodedGuid;
    guid(encodedGuid, descriptor.guid);
    descriptor.group = crc32(0, reinterpret_cast<const Bytef*>(encodedGuid.data()), encodedGuid.size()) % 100;

    std::string output;
    number(output, 0xB1FE3AA2);
    number(output, 3);
    number(output, 66);
    number(output, compressed.size());
    output += encodedGuid;
    number(output, descriptor.rollingHash, 8);
    number(output, 1, 1);
    digest(output, descriptor.sha);
    number(output, 3, 1);
    number(output, descriptor.windowSize);
    return output + compressed;
}

std::string writeManifest(const content::Manifest& manifest) {
    std::string data;
    std::string meta;
    number(meta, 0, 1);
    number(meta, feature);
    number(meta, 0, 1);
    number(meta, 0);
    fstring(meta, manifest.appName);
    fstring(meta, manifest.buildVersion);
    // Launch executable and command, prerequisite count, name, path and args.
    for (int index = 0; index < 6; ++index) {
        number(meta, 0);
    }
    section(data, meta);

    std::string chunks;
    number(chunks, 0, 1);
    number(chunks, manifest.chunks.size());
    for (const auto& [key, chunk] : manifest.chunks) {
        guid(chunks, key);
    }
    for (const auto& [key, chunk] : manifest.chunks) {
        number(chunks, chunk.rollingHash, 8);
    }
    for (const auto& [key, chunk] : manifest.chunks) {
        digest(chunks, chunk.sha);
    }
    for (const auto& [key, chunk] : manifest.chunks) {
        number(chunks, chunk.group, 1);
    }
    for (const auto& [key, chunk] : manifest.chunks) {
        number(chunks, chunk.windowSize);
    }
    for (const auto& [key, chunk] : manifest.chunks) {
        number(chunks, chunk.downloadSize, 8);
    }
    section(data, chunks);

    std::string files;
    number(files, 0, 1);
    number(files, manifest.files.size());
    for (const auto& file : manifest.files) {
        fstring(files, file.path);
    }
    for (std::size_t index = 0; index < manifest.files.size(); ++index) {
        number(files, 0); // Save entries lack symlink targets.
    }
    for (const auto& file : manifest.files) {
        digest(files, file.sha);
    }
    files.append(manifest.files.size(), '\0'); // File flags.
    for (std::size_t index = 0; index < manifest.files.size(); ++index) {
        number(files, 0); // Install tag count.
    }
    for (const auto& file : manifest.files) {
        number(files, file.parts.size());
        for (const auto& part : file.parts) {
            number(files, 28);
            guid(files, part.guid);
            number(files, part.offset);
            number(files, part.size);
        }
    }
    section(data, files);

    std::string fields;
    number(fields, 0, 1);
    number(fields, manifest.custom.size());
    for (const auto& [key, value] : manifest.custom) {
        fstring(fields, key);
    }
    for (const auto& [key, value] : manifest.custom) {
        fstring(fields, value);
    }
    section(data, fields);

    const auto compressed = packed(data);
    std::string output;
    number(output, 0x44BEC00C);
    number(output, 41);
    number(output, data.size());
    number(output, compressed.size());
    digest(output, content::sha1(data));
    number(output, 1, 1);
    number(output, feature);
    return output + compressed;
}
}
