// SPDX-License-Identifier: GPL-3.0-only
#include "ContentProvider/ChunkDownloader.hpp"
#include "Core/Crypto.hpp"
#include "Core/StringUtils.hpp"
#include "Protocol/Compression.hpp"

#include <openssl/evp.h>
#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <limits>
#include <memory>

#if !defined(_WIN32)
#  include <cerrno>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace readysteam::content_provider {

namespace {

uint16_t read_u16_le(std::span<const uint8_t> d, size_t off) noexcept {
    return static_cast<uint16_t>(d[off]) | (static_cast<uint16_t>(d[off + 1]) << 8);
}

uint32_t read_u32_le(std::span<const uint8_t> d, size_t off) noexcept {
    return static_cast<uint32_t>(d[off]) |
           (static_cast<uint32_t>(d[off + 1]) << 8) |
           (static_cast<uint32_t>(d[off + 2]) << 16) |
           (static_cast<uint32_t>(d[off + 3]) << 24);
}

uint32_t read_u32_be(std::span<const uint8_t> d, size_t off) noexcept {
    return (static_cast<uint32_t>(d[off]) << 24) |
           (static_cast<uint32_t>(d[off + 1]) << 16) |
           (static_cast<uint32_t>(d[off + 2]) << 8) |
           static_cast<uint32_t>(d[off + 3]);
}

void write_u16_le(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void write_u32_le(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

// ---------------------------------------------------------------------------
// Self-contained LZMA1 decoder for Steam VZip ('VZa') depot chunks
// ---------------------------------------------------------------------------
class Lzma1Decoder final {
public:
    bool decode(
        std::span<const uint8_t, 5> properties,
        std::span<const uint8_t> stream,
        uint32_t decompressed_size,
        std::vector<uint8_t>& out) {
        if (decompressed_size > ChunkDownloader::kMaxChunkUncompressedBytes) {
            return false;
        }
        if (decompressed_size == 0) {
            out.clear();
            return true;
        }

        const uint8_t prop0 = properties[0];
        if (prop0 >= 9u * 5u * 5u) {
            return false;
        }
        const uint32_t lc = prop0 % 9u;
        const uint32_t rem = prop0 / 9u;
        const uint32_t lp = rem % 5u;
        const uint32_t pb = rem / 5u;
        if (lc + lp > 8u) {
            return false;
        }

        if (stream.size() < 5u || stream[0] != 0x00u) {
            return false;
        }

        stream_ = stream;
        in_pos_ = 5u;
        range_ = 0xFFFFFFFFu;
        code_ = read_u32_be(stream, 1);
        failed_ = false;

        constexpr uint16_t kInitProb = 1024u;
        constexpr uint32_t kNumStates = 12u;
        constexpr uint32_t kNumPosStatesMax = 16u;

        std::array<uint16_t, kNumStates << 4> is_match{};
        std::array<uint16_t, kNumStates> is_rep{};
        std::array<uint16_t, kNumStates> is_rep_g0{};
        std::array<uint16_t, kNumStates> is_rep_g1{};
        std::array<uint16_t, kNumStates> is_rep_g2{};
        std::array<uint16_t, kNumStates << 4> is_rep0_long{};

        is_match.fill(kInitProb);
        is_rep.fill(kInitProb);
        is_rep_g0.fill(kInitProb);
        is_rep_g1.fill(kInitProb);
        is_rep_g2.fill(kInitProb);
        is_rep0_long.fill(kInitProb);

        std::array<std::array<uint16_t, 64>, 4> pos_slot_decoder{};
        for (auto& arr : pos_slot_decoder) {
            arr.fill(kInitProb);
        }
        std::array<uint16_t, 114> pos_decoders{};
        pos_decoders.fill(kInitProb);
        std::array<uint16_t, 16> align_decoder{};
        align_decoder.fill(kInitProb);

        struct LenDecoder {
            uint16_t choice{1024u};
            uint16_t choice2{1024u};
            std::array<std::array<uint16_t, 8>, kNumPosStatesMax> low{};
            std::array<std::array<uint16_t, 8>, kNumPosStatesMax> mid{};
            std::array<uint16_t, 256> high{};

            LenDecoder() {
                for (auto& a : low) a.fill(1024u);
                for (auto& a : mid) a.fill(1024u);
                high.fill(1024u);
            }
        };

        LenDecoder len_decoder;
        LenDecoder rep_len_decoder;

        auto decode_len = [&](LenDecoder& ld, uint32_t pos_state) -> uint32_t {
            if (decode_bit(ld.choice) == 0) {
                return decode_bit_tree(ld.low[pos_state].data(), 3u);
            }
            if (decode_bit(ld.choice2) == 0) {
                return 8u + decode_bit_tree(ld.mid[pos_state].data(), 3u);
            }
            return 16u + decode_bit_tree(ld.high.data(), 8u);
        };

        const uint32_t num_lit_states = 1u << (lc + lp);
        std::vector<uint16_t> lit_probs(num_lit_states * 0x300u, kInitProb);

        auto decode_literal = [&](uint32_t pos, uint8_t prev_byte, bool matched, uint8_t match_byte) -> uint8_t {
            const uint32_t lit_state =
                ((pos & ((1u << lp) - 1u)) << lc) | (prev_byte >> (8u - lc));
            uint16_t* probs = lit_probs.data() + static_cast<size_t>(lit_state) * 0x300u;

            uint32_t symbol = 1u;
            if (matched) {
                uint32_t mb = match_byte;
                do {
                    const uint32_t match_bit = (mb >> 7) & 1u;
                    mb <<= 1;
                    const uint32_t bit = decode_bit(probs[((1u + match_bit) << 8) + symbol]);
                    symbol = (symbol << 1) | bit;
                    if (match_bit != bit) {
                        while (symbol < 0x100u) {
                            symbol = (symbol << 1) | decode_bit(probs[symbol]);
                        }
                        break;
                    }
                } while (symbol < 0x100u);
            } else {
                while (symbol < 0x100u) {
                    symbol = (symbol << 1) | decode_bit(probs[symbol]);
                }
            }
            return static_cast<uint8_t>(symbol);
        };

        std::vector<uint8_t> result(decompressed_size, 0u);
        uint32_t out_pos = 0;
        uint32_t state = 0;
        uint32_t rep0 = 0;
        uint32_t rep1 = 0;
        uint32_t rep2 = 0;
        uint32_t rep3 = 0;

        const uint32_t pos_mask = (1u << pb) - 1u;

        while (out_pos < decompressed_size && !failed_) {
            const uint32_t pos_state = out_pos & pos_mask;
            if (decode_bit(is_match[(state << 4) + pos_state]) == 0) {
                const uint8_t prev = (out_pos > 0) ? result[out_pos - 1] : 0;
                const bool matched = state >= 7u;
                uint8_t match_byte = 0;
                if (matched) {
                    if (rep0 >= out_pos) {
                        return false;
                    }
                    match_byte = result[out_pos - rep0 - 1u];
                }
                result[out_pos++] = decode_literal(out_pos, prev, matched, match_byte);
                state = (state < 4u) ? 0u : (state < 10u ? state - 3u : state - 6u);
                continue;
            }

            uint32_t len = 0;
            if (decode_bit(is_rep[state]) == 1u) {
                if (decode_bit(is_rep_g0[state]) == 0u) {
                    if (decode_bit(is_rep0_long[(state << 4) + pos_state]) == 0u) {
                        if (rep0 >= out_pos) {
                            return false;
                        }
                        state = (state < 7u) ? 9u : 11u;
                        result[out_pos] = result[out_pos - rep0 - 1u];
                        ++out_pos;
                        continue;
                    }
                } else {
                    uint32_t dist = 0;
                    if (decode_bit(is_rep_g1[state]) == 0u) {
                        dist = rep1;
                    } else {
                        if (decode_bit(is_rep_g2[state]) == 0u) {
                            dist = rep2;
                        } else {
                            dist = rep3;
                            rep3 = rep2;
                        }
                        rep2 = rep1;
                    }
                    rep1 = rep0;
                    rep0 = dist;
                }
                len = decode_len(rep_len_decoder, pos_state) + 2u;
                state = (state < 7u) ? 8u : 11u;
            } else {
                rep3 = rep2;
                rep2 = rep1;
                rep1 = rep0;
                len = decode_len(len_decoder, pos_state) + 2u;
                state = (state < 7u) ? 7u : 10u;

                const uint32_t len_state = (len - 2u < 4u) ? (len - 2u) : 3u;
                const uint32_t pos_slot = decode_bit_tree(pos_slot_decoder[len_state].data(), 6u);
                if (pos_slot >= 4u) {
                    const uint32_t num_direct_bits = (pos_slot >> 1) - 1u;
                    rep0 = (2u | (pos_slot & 1u)) << num_direct_bits;
                    if (pos_slot < 14u) {
                        rep0 += decode_reverse_bit_tree(
                            pos_decoders.data() + rep0 - pos_slot - 1u,
                            num_direct_bits);
                    } else {
                        rep0 += decode_direct_bits(num_direct_bits - 4u) << 4;
                        rep0 += decode_reverse_bit_tree(align_decoder.data(), 4u);
                        if (rep0 == 0xFFFFFFFFu) {
                            break;
                        }
                    }
                } else {
                    rep0 = pos_slot;
                }
            }

            if (failed_ || rep0 >= out_pos || len == 0u) {
                return false;
            }
            const uint32_t copy_len = std::min<uint32_t>(len, decompressed_size - out_pos);
            for (uint32_t i = 0; i < copy_len; ++i) {
                result[out_pos] = result[out_pos - rep0 - 1u];
                ++out_pos;
            }
        }

        if (failed_ || out_pos != decompressed_size) {
            return false;
        }
        out = std::move(result);
        return true;
    }

private:
    void normalize() noexcept {
        if (range_ < (1u << 24)) {
            if (in_pos_ >= stream_.size()) {
                failed_ = true;
                return;
            }
            range_ <<= 8;
            code_ = (code_ << 8) | stream_[in_pos_++];
        }
    }

    uint32_t decode_bit(uint16_t& prob) noexcept {
        if (failed_) {
            return 0;
        }
        const uint32_t bound = (range_ >> 11) * prob;
        if (code_ < bound) {
            range_ = bound;
            prob = static_cast<uint16_t>(prob + ((2048u - prob) >> 5));
            normalize();
            return 0u;
        }
        range_ -= bound;
        code_ -= bound;
        prob = static_cast<uint16_t>(prob - (prob >> 5));
        normalize();
        return 1u;
    }

    uint32_t decode_direct_bits(uint32_t num_bits) noexcept {
        uint32_t result = 0;
        for (uint32_t i = num_bits; i > 0; --i) {
            if (failed_) {
                return 0;
            }
            range_ >>= 1;
            const uint32_t t = (code_ - range_) >> 31;
            code_ -= range_ & (t - 1u);
            result = (result << 1) | (1u - t);
            normalize();
        }
        return result;
    }

    uint32_t decode_bit_tree(uint16_t* probs, uint32_t num_bits) noexcept {
        uint32_t m = 1u;
        for (uint32_t i = 0; i < num_bits; ++i) {
            m = (m << 1) | decode_bit(probs[m]);
        }
        return m - (1u << num_bits);
    }

    uint32_t decode_reverse_bit_tree(uint16_t* probs, uint32_t num_bits) noexcept {
        uint32_t m = 1u;
        uint32_t symbol = 0;
        for (uint32_t i = 0; i < num_bits; ++i) {
            const uint32_t bit = decode_bit(probs[m]);
            m = (m << 1) | bit;
            symbol |= bit << i;
        }
        return symbol;
    }

    std::span<const uint8_t> stream_;
    size_t in_pos_{0};
    uint32_t range_{0xFFFFFFFFu};
    uint32_t code_{0};
    bool failed_{false};
};

rs_error_t decompress_vza(
    std::span<const uint8_t> payload,
    std::vector<uint8_t>& out_plain) {
    // Header: 'V','Z','a' + 4B crc/timestamp (7B) + 5B LZMA props + stream + 10B footer (4B crc + 4B size + 'z','v')
    constexpr size_t kHeaderLen = 7u;
    constexpr size_t kPropsLen = 5u;
    constexpr size_t kFooterLen = 10u;
    if (payload.size() < kHeaderLen + kPropsLen + kFooterLen) {
        return RS_ERR_PROTOCOL;
    }
    if (payload[0] != 'V' || payload[1] != 'Z' || payload[2] != 'a') {
        return RS_ERR_PROTOCOL;
    }

    const size_t footer_off = payload.size() - kFooterLen;
    if (payload[footer_off + 8] != 'z' || payload[footer_off + 9] != 'v') {
        return RS_ERR_PROTOCOL;
    }

    const uint32_t expected_crc = read_u32_le(payload, footer_off);
    const int32_t signed_size = static_cast<int32_t>(read_u32_le(payload, footer_off + 4));
    if (signed_size < 0 || static_cast<size_t>(signed_size) > ChunkDownloader::kMaxChunkUncompressedBytes) {
        return RS_ERR_PROTOCOL;
    }
    const uint32_t decompressed_size = static_cast<uint32_t>(signed_size);

    std::array<uint8_t, 5> props{};
    std::copy_n(payload.data() + kHeaderLen, 5, props.begin());
    const std::span<const uint8_t> lzma_stream =
        payload.subspan(kHeaderLen + kPropsLen, footer_off - (kHeaderLen + kPropsLen));

    Lzma1Decoder decoder;
    std::vector<uint8_t> decoded;
    if (!decoder.decode(props, lzma_stream, decompressed_size, decoded)) {
        return RS_ERR_PROTOCOL;
    }

    const uLong actual_crc = ::crc32(0L, decoded.data(), static_cast<uInt>(decoded.size()));
    if (static_cast<uint32_t>(actual_crc) != expected_crc) {
        return RS_ERR_CLOUD_INTEGRITY;
    }

    out_plain = std::move(decoded);
    return RS_OK;
}

rs_error_t decompress_vsza(
    std::span<const uint8_t> payload,
    std::vector<uint8_t>& out_plain) {
    // Header: 'V','S','Z','a' + 4B crc (8B) + zstd stream + 15B footer (4B crc + 4B size + 4B unk + 'z','s','v')
    constexpr size_t kHeaderLen = 8u;
    constexpr size_t kFooterLen = 15u;
    if (payload.size() < kHeaderLen + kFooterLen) {
        return RS_ERR_PROTOCOL;
    }
    if (payload[0] != 'V' || payload[1] != 'S' || payload[2] != 'Z' || payload[3] != 'a') {
        return RS_ERR_PROTOCOL;
    }

    const size_t footer_off = payload.size() - kFooterLen;
    if (payload[footer_off + 12] != 'z' ||
        payload[footer_off + 13] != 's' ||
        payload[footer_off + 14] != 'v') {
        return RS_ERR_PROTOCOL;
    }

    const uint32_t expected_crc = read_u32_le(payload, footer_off);
    const int32_t signed_size = static_cast<int32_t>(read_u32_le(payload, footer_off + 4));
    if (signed_size < 0 || static_cast<size_t>(signed_size) > ChunkDownloader::kMaxChunkUncompressedBytes) {
        return RS_ERR_PROTOCOL;
    }
    const uint32_t decompressed_size = static_cast<uint32_t>(signed_size);

    const std::span<const uint8_t> zstd_frame =
        payload.subspan(kHeaderLen, footer_off - kHeaderLen);

    std::vector<uint8_t> decoded;
    if (!protocol::zstd_decompress(zstd_frame, decoded, ChunkDownloader::kMaxChunkUncompressedBytes)) {
        return RS_ERR_PROTOCOL;
    }
    if (decoded.size() != decompressed_size) {
        return RS_ERR_PROTOCOL;
    }

    const uLong actual_crc = ::crc32(0L, decoded.data(), static_cast<uInt>(decoded.size()));
    if (static_cast<uint32_t>(actual_crc) != expected_crc) {
        return RS_ERR_CLOUD_INTEGRITY;
    }

    out_plain = std::move(decoded);
    return RS_OK;
}

rs_error_t decompress_pkzip(
    std::span<const uint8_t> payload,
    std::vector<uint8_t>& out_plain) {
    if (payload.size() < 30u ||
        payload[0] != 'P' || payload[1] != 'K' ||
        payload[2] != 0x03 || payload[3] != 0x04) {
        return RS_ERR_PROTOCOL;
    }

    const uint16_t flags = read_u16_le(payload, 6);
    const uint16_t method = read_u16_le(payload, 8);
    uint32_t expected_crc = read_u32_le(payload, 14);
    uint32_t comp_size = read_u32_le(payload, 18);
    uint32_t uncomp_size = read_u32_le(payload, 22);
    const uint16_t name_len = read_u16_le(payload, 26);
    const uint16_t extra_len = read_u16_le(payload, 28);

    const size_t data_offset = 30u + static_cast<size_t>(name_len) + static_cast<size_t>(extra_len);
    if (data_offset > payload.size()) {
        return RS_ERR_PROTOCOL;
    }

    if ((flags & 0x0008u) != 0u && comp_size == 0u) {
        const size_t search_start = payload.size() > (65535u + 22u)
            ? payload.size() - (65535u + 22u)
            : 0u;
        bool found_eocd = false;
        uint32_t cd_offset = 0;
        uint32_t cd_size = 0;
        for (size_t pos = payload.size() - 22u;; --pos) {
            if (payload[pos] == 'P' && payload[pos + 1] == 'K' &&
                payload[pos + 2] == 0x05 && payload[pos + 3] == 0x06) {
                cd_size = read_u32_le(payload, pos + 12);
                cd_offset = read_u32_le(payload, pos + 16);
                found_eocd = true;
                break;
            }
            if (pos == search_start) {
                break;
            }
        }
        if (!found_eocd ||
            static_cast<size_t>(cd_offset) + 46u > payload.size() ||
            cd_size < 46u ||
            payload[cd_offset] != 'P' || payload[cd_offset + 1] != 'K' ||
            payload[cd_offset + 2] != 0x01 || payload[cd_offset + 3] != 0x02) {
            return RS_ERR_PROTOCOL;
        }
        expected_crc = read_u32_le(payload, cd_offset + 16);
        comp_size = read_u32_le(payload, cd_offset + 20);
        uncomp_size = read_u32_le(payload, cd_offset + 24);
    }

    if (uncomp_size > ChunkDownloader::kMaxChunkUncompressedBytes ||
        static_cast<size_t>(comp_size) > payload.size() - data_offset) {
        return RS_ERR_PROTOCOL;
    }

    const std::span<const uint8_t> compressed = payload.subspan(data_offset, comp_size);
    std::vector<uint8_t> decoded;
    if (method == 0u) {
        decoded.assign(compressed.begin(), compressed.end());
    } else if (method == 8u) {
        if (!protocol::raw_deflate_inflate(compressed, decoded, ChunkDownloader::kMaxChunkUncompressedBytes)) {
            return RS_ERR_PROTOCOL;
        }
    } else if (method == 93u) {
        if (!protocol::zstd_decompress(compressed, decoded, ChunkDownloader::kMaxChunkUncompressedBytes)) {
            return RS_ERR_PROTOCOL;
        }
    } else {
        return RS_ERR_PROTOCOL;
    }

    if (uncomp_size != 0u && decoded.size() != uncomp_size) {
        return RS_ERR_PROTOCOL;
    }
    if (expected_crc != 0u) {
        const uLong actual_crc = ::crc32(0L, decoded.data(), static_cast<uInt>(decoded.size()));
        if (static_cast<uint32_t>(actual_crc) != expected_crc) {
            return RS_ERR_CLOUD_INTEGRITY;
        }
    }

    out_plain = std::move(decoded);
    return RS_OK;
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
    if (EVP_EncryptFinal_ex(ctx.get(), buf.data() + len1, &len2) != 1 || len1 + len2 != 16) {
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

bool raw_deflate_compress(std::span<const uint8_t> input, std::vector<uint8_t>& out) {
    z_stream zs{};
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return false;
    }
    struct Guard {
        z_stream* ptr;
        ~Guard() { deflateEnd(ptr); }
    } guard{&zs};

    zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(input.data()));
    zs.avail_in = static_cast<uInt>(input.size());

    std::vector<uint8_t> compressed;
    uint8_t buf[32768];
    int rc = Z_OK;
    do {
        zs.next_out = buf;
        zs.avail_out = sizeof(buf);
        rc = deflate(&zs, Z_FINISH);
        if (rc == Z_STREAM_ERROR) {
            return false;
        }
        const size_t produced = sizeof(buf) - zs.avail_out;
        if (produced > 0) {
            compressed.insert(compressed.end(), buf, buf + produced);
        }
    } while (zs.avail_out == 0);

    if (rc != Z_STREAM_END) {
        return false;
    }
    out = std::move(compressed);
    return true;
}

#if !defined(_WIN32)
class ScopedFd final {
public:
    ScopedFd() = default;
    explicit ScopedFd(int fd) noexcept : fd_(fd) {}
    ~ScopedFd() { reset(); }

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
    ScopedFd& operator=(ScopedFd&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = other.fd_;
            other.fd_ = -1;
        }
        return *this;
    }

    int get() const noexcept { return fd_; }
    bool valid() const noexcept { return fd_ >= 0; }
    void reset(int new_fd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = new_fd;
    }

private:
    int fd_{-1};
};

rs_error_t open_install_root_fd(const std::filesystem::path& install_dir, ScopedFd& out_fd) {
    if (install_dir.empty() || !install_dir.is_absolute()) {
        return RS_ERR_INVALID_ARG;
    }
    std::error_code ec;
    const auto lstat_status = std::filesystem::symlink_status(install_dir, ec);
    if (ec || !std::filesystem::exists(lstat_status) ||
        std::filesystem::is_symlink(lstat_status) ||
        !std::filesystem::is_directory(lstat_status)) {
        return RS_ERR_IO;
    }

    const int fd = ::open(install_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return RS_ERR_IO;
    }
    out_fd.reset(fd);
    return RS_OK;
}

rs_error_t traverse_confined_dir(
    int root_fd,
    std::span<const std::string> dir_parts,
    bool create_missing,
    ScopedFd& out_dir_fd) {
    const int dup_fd = ::dup(root_fd);
    if (dup_fd < 0) {
        return RS_ERR_IO;
    }
    ScopedFd current(dup_fd);

    for (const std::string& part : dir_parts) {
        if (create_missing) {
            if (::mkdirat(current.get(), part.c_str(), 0755) != 0 && errno != EEXIST) {
                return RS_ERR_IO;
            }
        }
        const int next_fd = ::openat(
            current.get(),
            part.c_str(),
            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next_fd < 0) {
            return RS_ERR_IO;
        }
        current.reset(next_fd);
    }

    out_dir_fd = std::move(current);
    return RS_OK;
}

bool pwrite_all(int fd, uint64_t offset, std::span<const uint8_t> data) noexcept {
    size_t written = 0;
    while (written < data.size()) {
        const ssize_t n = ::pwrite(
            fd,
            data.data() + written,
            data.size() - written,
            static_cast<off_t>(offset + written));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        written += static_cast<size_t>(n);
    }
    return true;
}
#endif

bool validate_confined_symlink_target(
    std::span<const std::string> parent_parts,
    std::string_view raw_target,
    std::string& out_normalized) {
    if (raw_target.empty() || raw_target.size() > 4096u) {
        return false;
    }
    if (raw_target.find('\0') != std::string_view::npos ||
        raw_target.front() == '/' ||
        raw_target.front() == '\\' ||
        raw_target.find("://") != std::string_view::npos ||
        raw_target.find(':') != std::string_view::npos) {
        return false;
    }

    std::string normalized(raw_target);
    std::replace(normalized.begin(), normalized.end(), '\\', '/');

    int depth = static_cast<int>(parent_parts.size());
    size_t pos = 0;
    while (pos <= normalized.size()) {
        const size_t slash = normalized.find('/', pos);
        const std::string_view seg = (slash == std::string_view::npos)
            ? std::string_view(normalized).substr(pos)
            : std::string_view(normalized).substr(pos, slash - pos);
        if (seg == "..") {
            --depth;
            if (depth < 0) {
                return false;
            }
        } else if (!seg.empty() && seg != ".") {
            ++depth;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1;
    }

    out_normalized = std::move(normalized);
    return true;
}

} // namespace

rs_error_t ChunkDownloader::decompress_payload(
    std::span<const uint8_t> compressed_payload,
    uint32_t expected_uncompressed_size,
    std::vector<uint8_t>& out_plain) {
    if (compressed_payload.size() < 4u ||
        expected_uncompressed_size > kMaxChunkUncompressedBytes) {
        return RS_ERR_PROTOCOL;
    }

    rs_error_t err = RS_ERR_PROTOCOL;
    std::vector<uint8_t> plain;

    if (compressed_payload[0] == 'V' && compressed_payload[1] == 'S' &&
        compressed_payload[2] == 'Z' && compressed_payload[3] == 'a') {
        err = decompress_vsza(compressed_payload, plain);
    } else if (compressed_payload[0] == 'V' && compressed_payload[1] == 'Z' &&
               compressed_payload[2] == 'a') {
        err = decompress_vza(compressed_payload, plain);
    } else if (compressed_payload[0] == 'P' && compressed_payload[1] == 'K' &&
               compressed_payload[2] == 0x03 && compressed_payload[3] == 0x04) {
        err = decompress_pkzip(compressed_payload, plain);
    } else if (compressed_payload[0] == 0x28u && compressed_payload[1] == 0xB5u &&
               compressed_payload[2] == 0x2Fu && compressed_payload[3] == 0xFDu) {
        err = protocol::zstd_decompress(compressed_payload, plain, kMaxChunkUncompressedBytes)
            ? RS_OK
            : RS_ERR_PROTOCOL;
    } else {
        return RS_ERR_PROTOCOL;
    }

    if (err != RS_OK) {
        return err;
    }
    if (expected_uncompressed_size > 0u && plain.size() != expected_uncompressed_size) {
        return RS_ERR_PROTOCOL;
    }

    out_plain = std::move(plain);
    return RS_OK;
}

rs_error_t ChunkDownloader::decode_chunk(
    const DepotChunkData& chunk,
    std::span<const uint8_t> encrypted_bytes,
    std::span<const uint8_t, 32> depot_key,
    std::vector<uint8_t>& out_plain) {
    if (encrypted_bytes.size() < 32u || (encrypted_bytes.size() % 16u) != 0u) {
        return RS_ERR_PROTOCOL;
    }
    if (chunk.cb_original > kMaxChunkUncompressedBytes) {
        return RS_ERR_PROTOCOL;
    }
    if (chunk.cb_compressed > 0u && encrypted_bytes.size() != chunk.cb_compressed) {
        return RS_ERR_PROTOCOL;
    }

    std::vector<uint8_t> iv_vec;
    if (!core::aes_256_ecb_decrypt(
            depot_key,
            encrypted_bytes.subspan(0, 16),
            false,
            iv_vec) ||
        iv_vec.size() != 16u) {
        return RS_ERR_CLOUD_INTEGRITY;
    }

    std::array<uint8_t, 16> iv{};
    std::copy_n(iv_vec.begin(), 16, iv.begin());

    std::vector<uint8_t> compressed_payload;
    if (!core::aes_256_cbc_decrypt(
            depot_key,
            iv,
            encrypted_bytes.subspan(16),
            true,
            compressed_payload)) {
        return RS_ERR_CLOUD_INTEGRITY;
    }

    std::vector<uint8_t> plain;
    const rs_error_t decomp_err = decompress_payload(compressed_payload, chunk.cb_original, plain);
    if (decomp_err != RS_OK) {
        return decomp_err;
    }

    if (plain.size() != chunk.cb_original) {
        return RS_ERR_CLOUD_INTEGRITY;
    }

    if (chunk.crc != 0u) {
        const uLong actual_adler = ::adler32(0L, plain.data(), static_cast<uInt>(plain.size()));
        if (static_cast<uint32_t>(actual_adler) != chunk.crc) {
            return RS_ERR_CLOUD_INTEGRITY;
        }
    }

    std::array<uint8_t, 20> actual_sha{};
    if (!core::sha1(plain, actual_sha)) {
        return RS_ERR_INTERNAL;
    }
    if (!core::constant_time_equal(actual_sha, chunk.sha)) {
        return RS_ERR_CLOUD_INTEGRITY;
    }

    out_plain = std::move(plain);
    return RS_OK;
}

bool ChunkDownloader::is_safe_relative_path(
    std::string_view rel_path,
    std::vector<std::string>& out_parts) noexcept {
    out_parts.clear();
    if (rel_path.empty() || rel_path.size() > 32768u) {
        return false;
    }
    if (rel_path.find('\0') != std::string_view::npos ||
        rel_path.front() == '/' ||
        rel_path.front() == '\\' ||
        rel_path.find("://") != std::string_view::npos ||
        rel_path.find(':') != std::string_view::npos) {
        return false;
    }
    if (rel_path.size() >= 2 &&
        std::isalpha(static_cast<unsigned char>(rel_path[0])) &&
        rel_path[1] == ':') {
        return false;
    }

    std::string normalized(rel_path);
    std::replace(normalized.begin(), normalized.end(), '\\', '/');

    size_t pos = 0;
    while (pos <= normalized.size()) {
        const size_t slash = normalized.find('/', pos);
        const std::string_view part = (slash == std::string_view::npos)
            ? std::string_view(normalized).substr(pos)
            : std::string_view(normalized).substr(pos, slash - pos);
        if (part == "." || part == "..") {
            out_parts.clear();
            return false;
        }
        if (!part.empty()) {
            out_parts.emplace_back(part);
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1;
    }

    return !out_parts.empty();
}

rs_error_t ChunkDownloader::download_manifest_files(
    const DepotManifest& manifest,
    std::span<const uint8_t, 32> depot_key,
    const std::filesystem::path& install_dir,
    const ChunkFetchFn& fetch_chunk,
    const ProgressCallback& on_progress,
    std::atomic<bool>& cancel_flag,
    ChunkDownloadSummary* out_summary) const {
    if (cancel_flag.load(std::memory_order_acquire)) {
        return RS_ERR_CANCELLED;
    }
    if (manifest.filenames_encrypted || !fetch_chunk) {
        return RS_ERR_INVALID_ARG;
    }

#if defined(_WIN32)
    (void)depot_key;
    (void)install_dir;
    (void)on_progress;
    (void)out_summary;
    return RS_ERR_NOT_IMPLEMENTED;
#else
    ScopedFd root_fd;
    const rs_error_t root_err = open_install_root_fd(install_dir, root_fd);
    if (root_err != RS_OK) {
        return root_err;
    }

    uint64_t total_bytes = 0;
    for (const auto& file : manifest.files) {
        if (!file.is_directory() && !file.is_symlink()) {
            if (total_bytes > std::numeric_limits<uint64_t>::max() - file.size) {
                return RS_ERR_PROTOCOL;
            }
            total_bytes += file.size;
        }
    }

    ChunkDownloadSummary summary;
    uint64_t bytes_completed = 0;
    uint64_t network_bytes = 0;

    auto emit_progress = [&](std::string_view current_file, std::string_view phase) {
        if (on_progress) {
            ChunkDownloadProgress p;
            p.bytes_completed = bytes_completed;
            p.bytes_total = total_bytes;
            p.network_bytes_received = network_bytes;
            p.current_file = std::string(current_file);
            p.phase = std::string(phase);
            on_progress(p);
        }
    };

    emit_progress({}, "verifying");

    // Pre-validate every entry path before touching disk.
    std::vector<std::vector<std::string>> parsed_paths;
    parsed_paths.reserve(manifest.files.size());
    for (const auto& file : manifest.files) {
        std::vector<std::string> parts;
        if (!is_safe_relative_path(file.filename, parts)) {
            return RS_ERR_PROTOCOL;
        }
        parsed_paths.push_back(std::move(parts));
    }

    for (size_t idx = 0; idx < manifest.files.size(); ++idx) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            return RS_ERR_CANCELLED;
        }

        const DepotFileEntry& file = manifest.files[idx];
        const auto& parts = parsed_paths[idx];

        if (file.is_directory()) {
            ScopedFd dir_fd;
            const rs_error_t dir_err = traverse_confined_dir(root_fd.get(), parts, true, dir_fd);
            if (dir_err != RS_OK) {
                return dir_err;
            }
            ++summary.directories_created;
            continue;
        }

        const std::span<const std::string> parent_parts(parts.data(), parts.size() - 1u);
        const std::string& leaf_name = parts.back();

        ScopedFd parent_fd;
        const rs_error_t parent_err = traverse_confined_dir(root_fd.get(), parent_parts, true, parent_fd);
        if (parent_err != RS_OK) {
            return parent_err;
        }

        if (file.is_symlink()) {
            std::string normalized_target;
            if (!validate_confined_symlink_target(parent_parts, file.linktarget, normalized_target)) {
                return RS_ERR_PROTOCOL;
            }
            struct stat st{};
            if (::fstatat(parent_fd.get(), leaf_name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
                if (S_ISDIR(st.st_mode)) {
                    return RS_ERR_IO;
                }
                if (::unlinkat(parent_fd.get(), leaf_name.c_str(), 0) != 0) {
                    return RS_ERR_IO;
                }
            }
            if (::symlinkat(normalized_target.c_str(), parent_fd.get(), leaf_name.c_str()) != 0) {
                return RS_ERR_IO;
            }
            ++summary.symlinks_created;
            continue;
        }

        // Refuse to overwrite an existing symlink or directory at destination.
        struct stat existing_st{};
        if (::fstatat(parent_fd.get(), leaf_name.c_str(), &existing_st, AT_SYMLINK_NOFOLLOW) == 0) {
            if (S_ISLNK(existing_st.st_mode) || S_ISDIR(existing_st.st_mode)) {
                return RS_ERR_IO;
            }
        }

        std::array<uint8_t, 8> rnd{};
        if (!core::random_bytes(rnd)) {
            return RS_ERR_INTERNAL;
        }
        const std::string staged_name = ".readysteam.tmp." + core::hex_encode(rnd);
        const int tmp_raw = ::openat(
            parent_fd.get(),
            staged_name.c_str(),
            O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
            0600);
        if (tmp_raw < 0) {
            return RS_ERR_IO;
        }
        ScopedFd tmp_fd(tmp_raw);

        auto cleanup_staged = [&]() {
            tmp_fd.reset();
            ::unlinkat(parent_fd.get(), staged_name.c_str(), 0);
        };

        if (file.size > static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
            cleanup_staged();
            return RS_ERR_PROTOCOL;
        }
        if (file.size > 0u && ::ftruncate(tmp_fd.get(), static_cast<off_t>(file.size)) != 0) {
            cleanup_staged();
            return RS_ERR_IO;
        }

        for (const auto& chunk : file.chunks) {
            if (cancel_flag.load(std::memory_order_acquire)) {
                cleanup_staged();
                return RS_ERR_CANCELLED;
            }
            if (chunk.offset > file.size || chunk.cb_original > file.size - chunk.offset) {
                cleanup_staged();
                return RS_ERR_PROTOCOL;
            }

            std::vector<uint8_t> encrypted;
            const rs_error_t fetch_err = fetch_chunk(chunk, encrypted, cancel_flag);
            if (fetch_err != RS_OK) {
                cleanup_staged();
                return fetch_err;
            }
            network_bytes += encrypted.size();

            std::vector<uint8_t> plain;
            const rs_error_t dec_err = decode_chunk(chunk, encrypted, depot_key, plain);
            if (dec_err != RS_OK) {
                cleanup_staged();
                return dec_err;
            }

            if (!pwrite_all(tmp_fd.get(), chunk.offset, plain)) {
                cleanup_staged();
                return RS_ERR_IO;
            }

            ++summary.chunks_decoded;
            summary.bytes_written += plain.size();
            bytes_completed += plain.size();
            emit_progress(file.filename, "downloading");
        }

        if (::fchmod(tmp_fd.get(), file.is_executable() ? 0755 : 0644) != 0) {
            cleanup_staged();
            return RS_ERR_IO;
        }
        ::fsync(tmp_fd.get());
        tmp_fd.reset();

        if (::renameat(parent_fd.get(), staged_name.c_str(), parent_fd.get(), leaf_name.c_str()) != 0) {
            ::unlinkat(parent_fd.get(), staged_name.c_str(), 0);
            return RS_ERR_IO;
        }
        ++summary.files_written;
    }

    summary.network_bytes_received = network_bytes;
    if (out_summary) {
        *out_summary = summary;
    }
    emit_progress({}, "verifying");
    return RS_OK;
#endif
}

rs_error_t ChunkDownloader::download_manifest_files(
    const DepotManifest& manifest,
    std::span<const uint8_t, 32> depot_key,
    const std::filesystem::path& install_dir,
    const CDNClient& cdn_client,
    const CDNServerInfo& server,
    std::string_view cdn_auth_token,
    const ProgressCallback& on_progress,
    std::atomic<bool>& cancel_flag,
    ChunkDownloadSummary* out_summary,
    const CDNServerInfo* proxy_server,
    bool allow_insecure_http_for_tests) const {
    const uint32_t depot_id = manifest.depot_id;
    ChunkFetchFn fetcher = [&](const DepotChunkData& chunk,
                               std::vector<uint8_t>& out_encrypted,
                               std::atomic<bool>& cancel) -> rs_error_t {
        return cdn_client.fetch_chunk(
            server,
            depot_id,
            chunk.sha_hex(),
            chunk.cb_compressed,
            cdn_auth_token,
            out_encrypted,
            cancel,
            std::chrono::seconds(30),
            proxy_server,
            allow_insecure_http_for_tests);
    };
    return download_manifest_files(
        manifest,
        depot_key,
        install_dir,
        fetcher,
        on_progress,
        cancel_flag,
        out_summary);
}

bool ChunkDownloader::encrypt_raw_payload_for_test(
    std::span<const uint8_t, 32> depot_key,
    std::span<const uint8_t> compressed_payload,
    std::vector<uint8_t>& out_encrypted_chunk,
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

    std::vector<uint8_t> cipher;
    if (!aes_256_cbc_encrypt_pkcs7(depot_key, iv, compressed_payload, cipher)) {
        return false;
    }

    out_encrypted_chunk.clear();
    out_encrypted_chunk.reserve(16u + cipher.size());
    out_encrypted_chunk.insert(out_encrypted_chunk.end(), encrypted_iv.begin(), encrypted_iv.end());
    out_encrypted_chunk.insert(out_encrypted_chunk.end(), cipher.begin(), cipher.end());
    return true;
}

bool ChunkDownloader::encrypt_chunk_for_test(
    std::span<const uint8_t, 32> depot_key,
    std::span<const uint8_t> plaintext,
    TestCompression compression,
    std::vector<uint8_t>& out_encrypted_chunk,
    std::span<const uint8_t> iv_override) {
    if (plaintext.size() > kMaxChunkUncompressedBytes) {
        return false;
    }

    std::vector<uint8_t> payload;
    const uint32_t crc = static_cast<uint32_t>(
        ::crc32(0L, plaintext.data(), static_cast<uInt>(plaintext.size())));

    if (compression == TestCompression::VZstd) {
        const size_t max_zstd = ZSTD_compressBound(plaintext.size());
        std::vector<uint8_t> zstd_frame(max_zstd);
        const size_t zstd_size = ZSTD_compress(
            zstd_frame.data(),
            zstd_frame.size(),
            plaintext.data(),
            plaintext.size(),
            3);
        if (ZSTD_isError(zstd_size)) {
            return false;
        }
        zstd_frame.resize(zstd_size);

        payload.reserve(8u + zstd_frame.size() + 15u);
        payload.push_back('V');
        payload.push_back('S');
        payload.push_back('Z');
        payload.push_back('a');
        write_u32_le(payload, crc);
        payload.insert(payload.end(), zstd_frame.begin(), zstd_frame.end());
        write_u32_le(payload, crc);
        write_u32_le(payload, static_cast<uint32_t>(plaintext.size()));
        write_u32_le(payload, 0u);
        payload.push_back('z');
        payload.push_back('s');
        payload.push_back('v');
    } else {
        uint16_t method = 0u;
        std::vector<uint8_t> body;
        if (compression == TestCompression::PKZipDeflate) {
            method = 8u;
            if (!raw_deflate_compress(plaintext, body)) {
                return false;
            }
        } else {
            body.assign(plaintext.begin(), plaintext.end());
        }

        // Single-entry PKZip local file header + central directory + EOCD
        constexpr char kEntryName[] = "chunk";
        constexpr uint16_t kNameLen = 5u;
        payload.reserve(30u + kNameLen + body.size() + 46u + kNameLen + 22u);

        // Local file header
        write_u32_le(payload, 0x04034B50u);
        write_u16_le(payload, 20u);
        write_u16_le(payload, 0u);
        write_u16_le(payload, method);
        write_u16_le(payload, 0u);
        write_u16_le(payload, 0u);
        write_u32_le(payload, crc);
        write_u32_le(payload, static_cast<uint32_t>(body.size()));
        write_u32_le(payload, static_cast<uint32_t>(plaintext.size()));
        write_u16_le(payload, kNameLen);
        write_u16_le(payload, 0u);
        payload.insert(payload.end(), kEntryName, kEntryName + kNameLen);
        payload.insert(payload.end(), body.begin(), body.end());

        const uint32_t cd_offset = static_cast<uint32_t>(payload.size());
        write_u32_le(payload, 0x02014B50u);
        write_u16_le(payload, 20u);
        write_u16_le(payload, 20u);
        write_u16_le(payload, 0u);
        write_u16_le(payload, method);
        write_u16_le(payload, 0u);
        write_u16_le(payload, 0u);
        write_u32_le(payload, crc);
        write_u32_le(payload, static_cast<uint32_t>(body.size()));
        write_u32_le(payload, static_cast<uint32_t>(plaintext.size()));
        write_u16_le(payload, kNameLen);
        write_u16_le(payload, 0u);
        write_u16_le(payload, 0u);
        write_u16_le(payload, 0u);
        write_u16_le(payload, 0u);
        write_u32_le(payload, 0u);
        write_u32_le(payload, 0u);
        payload.insert(payload.end(), kEntryName, kEntryName + kNameLen);

        const uint32_t cd_size = static_cast<uint32_t>(payload.size()) - cd_offset;
        write_u32_le(payload, 0x06054B50u);
        write_u16_le(payload, 0u);
        write_u16_le(payload, 0u);
        write_u16_le(payload, 1u);
        write_u16_le(payload, 1u);
        write_u32_le(payload, cd_size);
        write_u32_le(payload, cd_offset);
        write_u16_le(payload, 0u);
    }

    return encrypt_raw_payload_for_test(depot_key, payload, out_encrypted_chunk, iv_override);
}

} // namespace readysteam::content_provider
