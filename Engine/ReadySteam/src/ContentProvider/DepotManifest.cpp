// SPDX-License-Identifier: GPL-3.0-only
#include "ContentProvider/DepotManifest.hpp"
#include "Core/Crypto.hpp"
#include "Core/StringUtils.hpp"
#include "Protocol/Compression.hpp"

#include "content_manifest.pb.h"

#include <openssl/evp.h>
#include <zlib.h>

#include <algorithm>
#include <cstring>
#include <memory>

namespace readysteam::content_provider {

namespace {

uint16_t read_u16_le(std::span<const uint8_t> data, size_t offset) noexcept {
    return static_cast<uint16_t>(data[offset]) |
           (static_cast<uint16_t>(data[offset + 1]) << 8);
}

uint32_t read_u32_le(std::span<const uint8_t> data, size_t offset) noexcept {
    return static_cast<uint32_t>(data[offset]) |
           (static_cast<uint32_t>(data[offset + 1]) << 8) |
           (static_cast<uint32_t>(data[offset + 2]) << 16) |
           (static_cast<uint32_t>(data[offset + 3]) << 24);
}

void write_u32_le(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
}

std::string normalize_separators(std::string s) {
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

bool try_extract_zip_single_entry(
    std::span<const uint8_t> zip_bytes,
    std::vector<uint8_t>& out_payload,
    size_t max_output_bytes) {
    if (zip_bytes.size() < 30 ||
        zip_bytes[0] != 'P' || zip_bytes[1] != 'K' ||
        zip_bytes[2] != 0x03 || zip_bytes[3] != 0x04) {
        return false;
    }

    const uint16_t flags = read_u16_le(zip_bytes, 6);
    const uint16_t method = read_u16_le(zip_bytes, 8);
    uint32_t expected_crc = read_u32_le(zip_bytes, 14);
    uint32_t comp_size = read_u32_le(zip_bytes, 18);
    uint32_t uncomp_size = read_u32_le(zip_bytes, 22);
    const uint16_t name_len = read_u16_le(zip_bytes, 26);
    const uint16_t extra_len = read_u16_le(zip_bytes, 28);

    const size_t data_offset = 30u + static_cast<size_t>(name_len) + static_cast<size_t>(extra_len);
    if (data_offset > zip_bytes.size()) {
        return false;
    }

    // Handle Zip64/streaming data descriptors when local header sets bit 3.
    if ((flags & 0x0008u) != 0u && comp_size == 0u) {
        const size_t search_start = zip_bytes.size() > (65535u + 22u)
            ? zip_bytes.size() - (65535u + 22u)
            : 0u;
        bool found_eocd = false;
        uint32_t cd_offset = 0;
        uint32_t cd_size = 0;
        for (size_t pos = zip_bytes.size() - 22u;; --pos) {
            if (zip_bytes[pos] == 'P' && zip_bytes[pos + 1] == 'K' &&
                zip_bytes[pos + 2] == 0x05 && zip_bytes[pos + 3] == 0x06) {
                cd_size = read_u32_le(zip_bytes, pos + 12);
                cd_offset = read_u32_le(zip_bytes, pos + 16);
                found_eocd = true;
                break;
            }
            if (pos == search_start) {
                break;
            }
        }
        if (!found_eocd ||
            static_cast<size_t>(cd_offset) + 46u > zip_bytes.size() ||
            cd_size < 46u ||
            zip_bytes[cd_offset] != 'P' || zip_bytes[cd_offset + 1] != 'K' ||
            zip_bytes[cd_offset + 2] != 0x01 || zip_bytes[cd_offset + 3] != 0x02) {
            return false;
        }
        expected_crc = read_u32_le(zip_bytes, cd_offset + 16);
        comp_size = read_u32_le(zip_bytes, cd_offset + 20);
        uncomp_size = read_u32_le(zip_bytes, cd_offset + 24);
    }

    if (uncomp_size > max_output_bytes ||
        static_cast<size_t>(comp_size) > zip_bytes.size() - data_offset) {
        return false;
    }

    const std::span<const uint8_t> compressed = zip_bytes.subspan(data_offset, comp_size);
    std::vector<uint8_t> decoded;
    if (method == 0u) {
        decoded.assign(compressed.begin(), compressed.end());
    } else if (method == 8u) {
        if (!protocol::raw_deflate_inflate(compressed, decoded, max_output_bytes)) {
            return false;
        }
    } else if (method == 93u) {
        if (!protocol::zstd_decompress(compressed, decoded, max_output_bytes)) {
            return false;
        }
    } else {
        return false;
    }

    if (uncomp_size != 0u && decoded.size() != uncomp_size) {
        return false;
    }
    if (expected_crc != 0u) {
        const uLong actual_crc = ::crc32(0L, decoded.data(), static_cast<uInt>(decoded.size()));
        if (static_cast<uint32_t>(actual_crc) != expected_crc) {
            return false;
        }
    }

    out_payload = std::move(decoded);
    return true;
}

bool unwrap_manifest_bytes(
    std::span<const uint8_t> raw_bytes,
    std::vector<uint8_t>& storage,
    std::span<const uint8_t>& out_binary) {
    if (raw_bytes.size() < 4 || raw_bytes.size() > DepotManifest::kMaxManifestBytes) {
        return false;
    }

    // ZIP archive ('PK\x03\x04')
    if (raw_bytes[0] == 'P' && raw_bytes[1] == 'K' &&
        raw_bytes[2] == 0x03 && raw_bytes[3] == 0x04) {
        if (!try_extract_zip_single_entry(raw_bytes, storage, DepotManifest::kMaxManifestBytes)) {
            return false;
        }
        out_binary = storage;
        return true;
    }

    // Zstd frame (0xFD2FB528 little-endian)
    if (raw_bytes[0] == 0x28u && raw_bytes[1] == 0xB5u &&
        raw_bytes[2] == 0x2Fu && raw_bytes[3] == 0xFDu) {
        if (!protocol::zstd_decompress(raw_bytes, storage, DepotManifest::kMaxManifestBytes)) {
            return false;
        }
        out_binary = storage;
        return true;
    }

    // Raw binary manifest starts with one of the known section magics.
    const uint32_t magic = read_u32_le(raw_bytes, 0);
    if (magic == DepotManifest::kPayloadMagic ||
        magic == DepotManifest::kMetadataMagic ||
        magic == DepotManifest::kSignatureMagic ||
        magic == DepotManifest::kEndOfManifestMagic) {
        out_binary = raw_bytes;
        return true;
    }

    // Optional zlib-wrapped manifest payload.
    if (raw_bytes[0] == 0x78u &&
        (raw_bytes[1] == 0x01u || raw_bytes[1] == 0x5Eu ||
         raw_bytes[1] == 0x9Cu || raw_bytes[1] == 0xDAu)) {
        if (protocol::zlib_inflate(raw_bytes, storage, DepotManifest::kMaxManifestBytes)) {
            out_binary = storage;
            return true;
        }
    }

    return false;
}

bool decrypt_manifest_string(
    std::span<const uint8_t, 32> depot_key,
    std::string_view base64_cipher,
    std::string& out_plaintext) {
    std::vector<uint8_t> encrypted;
    if (!core::base64_decode(base64_cipher, encrypted)) {
        return false;
    }
    if (encrypted.size() < 32u || (encrypted.size() % 16u) != 0u) {
        return false;
    }

    std::vector<uint8_t> iv_vec;
    if (!core::aes_256_ecb_decrypt(
            depot_key,
            std::span<const uint8_t>(encrypted.data(), 16),
            false,
            iv_vec) ||
        iv_vec.size() != 16u) {
        return false;
    }

    std::array<uint8_t, 16> iv{};
    std::copy_n(iv_vec.begin(), 16, iv.begin());

    std::vector<uint8_t> plain;
    if (!core::aes_256_cbc_decrypt(
            depot_key,
            iv,
            std::span<const uint8_t>(encrypted.data() + 16, encrypted.size() - 16),
            true,
            plain)) {
        return false;
    }

    while (!plain.empty() && plain.back() == 0u) {
        plain.pop_back();
    }
    if (std::find(plain.begin(), plain.end(), 0u) != plain.end()) {
        return false;
    }

    std::string decoded(reinterpret_cast<const char*>(plain.data()), plain.size());
    out_plaintext = normalize_separators(std::move(decoded));
    return true;
}

bool aes_256_ecb_encrypt_block(
    std::span<const uint8_t, 32> key,
    std::span<const uint8_t, 16> block,
    std::array<uint8_t, 16>& out_cipher) {
    struct CtxDeleter {
        void operator()(EVP_CIPHER_CTX* c) const noexcept { EVP_CIPHER_CTX_free(c); }
    };
    std::unique_ptr<EVP_CIPHER_CTX, CtxDeleter> ctx(EVP_CIPHER_CTX_new());
    if (!ctx) {
        return false;
    }
    if (EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_ecb(), nullptr, key.data(), nullptr) != 1) {
        return false;
    }
    EVP_CIPHER_CTX_set_padding(ctx.get(), 0);

    std::array<uint8_t, 32> buf{};
    int len1 = 0;
    int len2 = 0;
    if (EVP_EncryptUpdate(ctx.get(), buf.data(), &len1, block.data(), 16) != 1) {
        return false;
    }
    if (EVP_EncryptFinal_ex(ctx.get(), buf.data() + len1, &len2) != 1) {
        return false;
    }
    if (len1 + len2 != 16) {
        return false;
    }
    std::copy_n(buf.begin(), 16, out_cipher.begin());
    return true;
}

bool aes_256_cbc_encrypt_pkcs7(
    std::span<const uint8_t, 32> key,
    std::span<const uint8_t, 16> iv,
    std::span<const uint8_t> plaintext,
    std::vector<uint8_t>& out_cipher) {
    struct CtxDeleter {
        void operator()(EVP_CIPHER_CTX* c) const noexcept { EVP_CIPHER_CTX_free(c); }
    };
    std::unique_ptr<EVP_CIPHER_CTX, CtxDeleter> ctx(EVP_CIPHER_CTX_new());
    if (!ctx) {
        return false;
    }
    if (EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_cbc(), nullptr, key.data(), iv.data()) != 1) {
        return false;
    }
    EVP_CIPHER_CTX_set_padding(ctx.get(), 1);

    std::vector<uint8_t> buf(plaintext.size() + 16u);
    int len1 = 0;
    int len2 = 0;
    if (!plaintext.empty() &&
        EVP_EncryptUpdate(
            ctx.get(),
            buf.data(),
            &len1,
            plaintext.data(),
            static_cast<int>(plaintext.size())) != 1) {
        return false;
    }
    if (EVP_EncryptFinal_ex(ctx.get(), buf.data() + len1, &len2) != 1) {
        return false;
    }
    buf.resize(static_cast<size_t>(len1 + len2));
    out_cipher = std::move(buf);
    return true;
}

} // namespace

std::string DepotChunkData::sha_hex() const {
    return core::hex_encode(sha, false);
}

bool DepotManifest::parse(std::span<const uint8_t> raw_bytes, DepotManifest& out, rs_error_t* out_error) {
    auto fail = [&](rs_error_t err) {
        if (out_error) {
            *out_error = err;
        }
        return false;
    };

    std::vector<uint8_t> unwrapped_storage;
    std::span<const uint8_t> binary;
    if (!unwrap_manifest_bytes(raw_bytes, unwrapped_storage, binary)) {
        return fail(RS_ERR_PROTOCOL);
    }
    if (binary.size() < 4 || binary.size() > kMaxManifestBytes) {
        return fail(RS_ERR_PROTOCOL);
    }

    ContentManifestPayload payload;
    ContentManifestMetadata metadata;
    ContentManifestSignature sig;
    bool seen_payload = false;
    bool seen_metadata = false;
    bool seen_signature = false;
    bool seen_eof = false;

    size_t offset = 0;
    while (offset + 4 <= binary.size()) {
        const uint32_t magic = read_u32_le(binary, offset);
        offset += 4;

        if (magic == kEndOfManifestMagic || magic == kSignatureMagic) {
            // In SteamKit2, 0x1B81B817 is Signature (length-prefixed) and 0x32C415AB is EOF.
            // If this magic sits at the exact terminal 4 bytes of the manifest, treat it as EOF;
            // otherwise consume the length-prefixed signature section.
            if (offset == binary.size()) {
                seen_eof = true;
                break;
            }
            if (seen_signature || offset + 4 > binary.size()) {
                return fail(RS_ERR_PROTOCOL);
            }
            const uint32_t len = read_u32_le(binary, offset);
            offset += 4;
            if (len > binary.size() - offset) {
                return fail(RS_ERR_PROTOCOL);
            }
            if (len > 0 && !sig.ParseFromArray(binary.data() + offset, static_cast<int>(len))) {
                return fail(RS_ERR_PROTOCOL);
            }
            seen_signature = true;
            offset += len;
            continue;
        }

        if (magic == kPayloadMagic) {
            if (seen_payload || offset + 4 > binary.size()) {
                return fail(RS_ERR_PROTOCOL);
            }
            const uint32_t len = read_u32_le(binary, offset);
            offset += 4;
            if (len > binary.size() - offset) {
                return fail(RS_ERR_PROTOCOL);
            }
            if (!payload.ParseFromArray(binary.data() + offset, static_cast<int>(len))) {
                return fail(RS_ERR_PROTOCOL);
            }
            seen_payload = true;
            offset += len;
            continue;
        }

        if (magic == kMetadataMagic) {
            if (seen_metadata || offset + 4 > binary.size()) {
                return fail(RS_ERR_PROTOCOL);
            }
            const uint32_t len = read_u32_le(binary, offset);
            offset += 4;
            if (len > binary.size() - offset) {
                return fail(RS_ERR_PROTOCOL);
            }
            if (!metadata.ParseFromArray(binary.data() + offset, static_cast<int>(len))) {
                return fail(RS_ERR_PROTOCOL);
            }
            seen_metadata = true;
            offset += len;
            continue;
        }

        return fail(RS_ERR_PROTOCOL);
    }

    if (!seen_payload || !seen_metadata || !seen_eof || offset != binary.size()) {
        return fail(RS_ERR_PROTOCOL);
    }

    DepotManifest parsed;
    parsed.depot_id = metadata.depot_id();
    parsed.manifest_gid = metadata.gid_manifest();
    parsed.creation_time = metadata.creation_time();
    parsed.filenames_encrypted = metadata.filenames_encrypted();
    parsed.cb_disk_original = metadata.cb_disk_original();
    parsed.cb_disk_compressed = metadata.cb_disk_compressed();
    parsed.unique_chunks = metadata.unique_chunks();
    parsed.crc_encrypted = metadata.crc_encrypted();
    parsed.crc_clear = metadata.crc_clear();
    if (sig.has_signature()) {
        const auto& s = sig.signature();
        parsed.signature.assign(s.begin(), s.end());
    }

    parsed.files.reserve(static_cast<size_t>(payload.mappings_size()));
    for (const auto& mapping : payload.mappings()) {
        DepotFileEntry entry;
        entry.filename = parsed.filenames_encrypted
            ? mapping.filename()
            : normalize_separators(mapping.filename());
        entry.size = mapping.size();
        entry.flags = mapping.flags();
        if (mapping.sha_filename().size() == 20u) {
            std::copy_n(
                reinterpret_cast<const uint8_t*>(mapping.sha_filename().data()),
                20,
                entry.sha_filename.begin());
        }
        if (mapping.sha_content().size() == 20u) {
            std::copy_n(
                reinterpret_cast<const uint8_t*>(mapping.sha_content().data()),
                20,
                entry.sha_content.begin());
        }
        entry.linktarget = parsed.filenames_encrypted
            ? mapping.linktarget()
            : normalize_separators(mapping.linktarget());

        entry.chunks.reserve(static_cast<size_t>(mapping.chunks_size()));
        for (const auto& proto_chunk : mapping.chunks()) {
            DepotChunkData chunk;
            if (proto_chunk.sha().size() != 20u) {
                return fail(RS_ERR_PROTOCOL);
            }
            std::copy_n(
                reinterpret_cast<const uint8_t*>(proto_chunk.sha().data()),
                20,
                chunk.sha.begin());
            chunk.crc = proto_chunk.crc();
            chunk.offset = proto_chunk.offset();
            chunk.cb_original = proto_chunk.cb_original();
            chunk.cb_compressed = proto_chunk.cb_compressed();
            entry.chunks.push_back(chunk);
        }

        parsed.files.push_back(std::move(entry));
    }

    out = std::move(parsed);
    if (out_error) {
        *out_error = RS_OK;
    }
    return true;
}

bool DepotManifest::decrypt_filenames(std::span<const uint8_t, 32> depot_key) {
    if (!filenames_encrypted) {
        return true;
    }

    std::vector<DepotFileEntry> decrypted_files = files;
    for (auto& file : decrypted_files) {
        if (!decrypt_manifest_string(depot_key, file.filename, file.filename)) {
            return false;
        }
        if (!file.linktarget.empty()) {
            if (!decrypt_manifest_string(depot_key, file.linktarget, file.linktarget)) {
                return false;
            }
        }
    }

    std::sort(
        decrypted_files.begin(),
        decrypted_files.end(),
        [](const DepotFileEntry& a, const DepotFileEntry& b) {
            const std::string la = core::ascii_tolower(a.filename);
            const std::string lb = core::ascii_tolower(b.filename);
            if (la != lb) {
                return la < lb;
            }
            return a.filename < b.filename;
        });

    files = std::move(decrypted_files);
    filenames_encrypted = false;
    return true;
}

bool DepotManifest::serialize_for_test(std::vector<uint8_t>& out) const {
    ContentManifestPayload payload;
    for (const auto& file : files) {
        auto* mapping = payload.add_mappings();
        mapping->set_filename(file.filename);
        mapping->set_size(file.size);
        mapping->set_flags(file.flags);
        mapping->set_sha_filename(file.sha_filename.data(), file.sha_filename.size());
        mapping->set_sha_content(file.sha_content.data(), file.sha_content.size());
        if (!file.linktarget.empty()) {
            mapping->set_linktarget(file.linktarget);
        }
        for (const auto& chunk : file.chunks) {
            auto* proto_chunk = mapping->add_chunks();
            proto_chunk->set_sha(chunk.sha.data(), chunk.sha.size());
            proto_chunk->set_crc(chunk.crc);
            proto_chunk->set_offset(chunk.offset);
            proto_chunk->set_cb_original(chunk.cb_original);
            proto_chunk->set_cb_compressed(chunk.cb_compressed);
        }
    }

    std::vector<uint8_t> payload_bytes(payload.ByteSizeLong());
    if (!payload_bytes.empty() &&
        !payload.SerializeToArray(payload_bytes.data(), static_cast<int>(payload_bytes.size()))) {
        return false;
    }

    ContentManifestMetadata metadata;
    metadata.set_depot_id(depot_id);
    metadata.set_gid_manifest(manifest_gid);
    metadata.set_creation_time(creation_time);
    metadata.set_filenames_encrypted(filenames_encrypted);
    metadata.set_cb_disk_original(cb_disk_original);
    metadata.set_cb_disk_compressed(cb_disk_compressed);
    metadata.set_unique_chunks(unique_chunks);
    metadata.set_crc_encrypted(crc_encrypted);
    metadata.set_crc_clear(crc_clear);

    std::vector<uint8_t> metadata_bytes(metadata.ByteSizeLong());
    if (!metadata_bytes.empty() &&
        !metadata.SerializeToArray(metadata_bytes.data(), static_cast<int>(metadata_bytes.size()))) {
        return false;
    }

    std::vector<uint8_t> sig_bytes;
    if (!signature.empty()) {
        ContentManifestSignature sig;
        sig.set_signature(signature.data(), signature.size());
        sig_bytes.resize(sig.ByteSizeLong());
        if (!sig.SerializeToArray(sig_bytes.data(), static_cast<int>(sig_bytes.size()))) {
            return false;
        }
    }

    out.clear();
    out.reserve(
        8 + payload_bytes.size() +
        8 + metadata_bytes.size() +
        8 + sig_bytes.size() + 4);

    write_u32_le(out, kPayloadMagic);
    write_u32_le(out, static_cast<uint32_t>(payload_bytes.size()));
    out.insert(out.end(), payload_bytes.begin(), payload_bytes.end());

    write_u32_le(out, kMetadataMagic);
    write_u32_le(out, static_cast<uint32_t>(metadata_bytes.size()));
    out.insert(out.end(), metadata_bytes.begin(), metadata_bytes.end());

    write_u32_le(out, kSignatureMagic);
    write_u32_le(out, static_cast<uint32_t>(sig_bytes.size()));
    out.insert(out.end(), sig_bytes.begin(), sig_bytes.end());

    write_u32_le(out, kEndOfManifestMagic);
    return true;
}

bool DepotManifest::encrypt_name_for_test(
    std::span<const uint8_t, 32> depot_key,
    std::string_view plaintext_name,
    std::string& out_base64,
    std::span<const uint8_t> iv_override) {
    std::array<uint8_t, 16> iv{};
    if (iv_override.empty()) {
        if (!core::random_bytes(iv)) {
            return false;
        }
    } else if (iv_override.size() == 16u) {
        std::copy(iv_override.begin(), iv_override.end(), iv.begin());
    } else {
        return false;
    }

    std::array<uint8_t, 16> encrypted_iv{};
    if (!aes_256_ecb_encrypt_block(depot_key, iv, encrypted_iv)) {
        return false;
    }

    std::vector<uint8_t> padded_input(plaintext_name.begin(), plaintext_name.end());
    padded_input.push_back(0u);

    std::vector<uint8_t> ciphertext;
    if (!aes_256_cbc_encrypt_pkcs7(depot_key, iv, padded_input, ciphertext)) {
        return false;
    }

    std::vector<uint8_t> combined;
    combined.reserve(16 + ciphertext.size());
    combined.insert(combined.end(), encrypted_iv.begin(), encrypted_iv.end());
    combined.insert(combined.end(), ciphertext.begin(), ciphertext.end());

    out_base64 = core::base64_encode(combined);
    return !out_base64.empty();
}

} // namespace readysteam::content_provider
