// SPDX-License-Identifier: GPL-3.0-only
#include "Core/Crypto.hpp"

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>

#include <cstring>
#include <limits>
#include <memory>

namespace readysteam::core {

namespace {

struct BnDeleter {
    void operator()(BIGNUM* bn) const noexcept { BN_clear_free(bn); }
};
struct ParamBuildDeleter {
    void operator()(OSSL_PARAM_BLD* bld) const noexcept { OSSL_PARAM_BLD_free(bld); }
};
struct ParamDeleter {
    void operator()(OSSL_PARAM* params) const noexcept { OSSL_PARAM_free(params); }
};
struct EvpPkeyCtxDeleter {
    void operator()(EVP_PKEY_CTX* ctx) const noexcept { EVP_PKEY_CTX_free(ctx); }
};
struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* pkey) const noexcept { EVP_PKEY_free(pkey); }
};
struct EvpMdCtxDeleter {
    void operator()(EVP_MD_CTX* ctx) const noexcept { EVP_MD_CTX_free(ctx); }
};
struct EvpMacDeleter {
    void operator()(EVP_MAC* mac) const noexcept { EVP_MAC_free(mac); }
};
struct EvpMacCtxDeleter {
    void operator()(EVP_MAC_CTX* ctx) const noexcept { EVP_MAC_CTX_free(ctx); }
};
struct EvpCipherCtxDeleter {
    void operator()(EVP_CIPHER_CTX* ctx) const noexcept { EVP_CIPHER_CTX_free(ctx); }
};

using BnPtr = std::unique_ptr<BIGNUM, BnDeleter>;
using ParamBuildPtr = std::unique_ptr<OSSL_PARAM_BLD, ParamBuildDeleter>;
using ParamPtr = std::unique_ptr<OSSL_PARAM, ParamDeleter>;
using EvpPkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, EvpPkeyCtxDeleter>;
using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using EvpMdCtxPtr = std::unique_ptr<EVP_MD_CTX, EvpMdCtxDeleter>;
using EvpMacPtr = std::unique_ptr<EVP_MAC, EvpMacDeleter>;
using EvpMacCtxPtr = std::unique_ptr<EVP_MAC_CTX, EvpMacCtxDeleter>;
using EvpCipherCtxPtr = std::unique_ptr<EVP_CIPHER_CTX, EvpCipherCtxDeleter>;

bool digest_bytes(const EVP_MD* md, std::span<const uint8_t> data, uint8_t* out, unsigned int expected_len) noexcept {
    if (!md || !out) {
        return false;
    }
    EvpMdCtxPtr ctx(EVP_MD_CTX_new());
    if (!ctx) {
        return false;
    }
    if (EVP_DigestInit_ex(ctx.get(), md, nullptr) != 1) {
        return false;
    }
    if (!data.empty() && EVP_DigestUpdate(ctx.get(), data.data(), data.size()) != 1) {
        return false;
    }
    unsigned int out_len = 0;
    if (EVP_DigestFinal_ex(ctx.get(), out, &out_len) != 1) {
        return false;
    }
    return out_len == expected_len;
}

} // namespace

SecretBuffer::SecretBuffer(size_t size) : data_(size, 0) {}

SecretBuffer::SecretBuffer(std::span<const uint8_t> bytes) : data_(bytes.begin(), bytes.end()) {}

SecretBuffer::SecretBuffer(std::string_view utf8)
    : data_(reinterpret_cast<const uint8_t*>(utf8.data()),
            reinterpret_cast<const uint8_t*>(utf8.data()) + utf8.size()) {}

SecretBuffer::~SecretBuffer() {
    cleanse();
}

SecretBuffer::SecretBuffer(const SecretBuffer& other) : data_(other.data_) {}

SecretBuffer& SecretBuffer::operator=(const SecretBuffer& other) {
    if (this != &other) {
        cleanse();
        data_ = other.data_;
    }
    return *this;
}

SecretBuffer::SecretBuffer(SecretBuffer&& other) noexcept : data_(std::move(other.data_)) {
    other.data_.clear();
}

SecretBuffer& SecretBuffer::operator=(SecretBuffer&& other) noexcept {
    if (this != &other) {
        cleanse();
        data_ = std::move(other.data_);
        other.data_.clear();
    }
    return *this;
}

void SecretBuffer::cleanse() noexcept {
    if (!data_.empty()) {
        OPENSSL_cleanse(data_.data(), data_.size());
    }
}

void SecretBuffer::clear() noexcept {
    cleanse();
    data_.clear();
}

void SecretBuffer::assign(std::span<const uint8_t> bytes) {
    cleanse();
    data_.assign(bytes.begin(), bytes.end());
}

void SecretBuffer::assign(std::string_view utf8) {
    cleanse();
    data_.assign(reinterpret_cast<const uint8_t*>(utf8.data()),
                 reinterpret_cast<const uint8_t*>(utf8.data()) + utf8.size());
}

void SecretBuffer::resize(size_t new_size) {
    if (new_size < data_.size()) {
        OPENSSL_cleanse(data_.data() + new_size, data_.size() - new_size);
    }
    data_.resize(new_size);
}

bool random_bytes(std::span<uint8_t> out) noexcept {
    if (out.empty()) {
        return true;
    }
    if (out.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return false;
    }
    return RAND_bytes(out.data(), static_cast<int>(out.size())) == 1;
}

bool sha1(std::span<const uint8_t> data, std::array<uint8_t, 20>& out_digest) noexcept {
    return digest_bytes(EVP_sha1(), data, out_digest.data(), static_cast<unsigned int>(out_digest.size()));
}

bool sha256(std::span<const uint8_t> data, std::array<uint8_t, 32>& out_digest) noexcept {
    return digest_bytes(EVP_sha256(), data, out_digest.data(), static_cast<unsigned int>(out_digest.size()));
}

bool hmac_sha256(
    std::span<const uint8_t> key,
    std::span<const uint8_t> data,
    std::array<uint8_t, 32>& out_mac) noexcept {
    EvpMacPtr mac(EVP_MAC_fetch(nullptr, "HMAC", nullptr));
    if (!mac) {
        return false;
    }
    EvpMacCtxPtr ctx(EVP_MAC_CTX_new(mac.get()));
    if (!ctx) {
        return false;
    }

    char digest_name[] = "SHA256";
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest_name, sizeof(digest_name) - 1),
        OSSL_PARAM_construct_end(),
    };

    if (EVP_MAC_init(ctx.get(), key.data(), key.size(), params) != 1) {
        return false;
    }
    if (!data.empty() && EVP_MAC_update(ctx.get(), data.data(), data.size()) != 1) {
        return false;
    }
    size_t mac_len = 0;
    if (EVP_MAC_final(ctx.get(), out_mac.data(), &mac_len, out_mac.size()) != 1) {
        return false;
    }
    return mac_len == out_mac.size();
}

bool constant_time_equal(std::span<const uint8_t> a, std::span<const uint8_t> b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    if (a.empty()) {
        return true;
    }
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

std::string base64_encode(std::span<const uint8_t> data) {
    if (data.empty()) {
        return {};
    }
    if (data.size() > static_cast<size_t>(std::numeric_limits<int>::max() / 4 * 3)) {
        return {};
    }
    const size_t encoded_len = 4 * ((data.size() + 2) / 3);
    std::string out(encoded_len, '\0');
    const int written = EVP_EncodeBlock(
        reinterpret_cast<unsigned char*>(out.data()),
        data.data(),
        static_cast<int>(data.size()));
    if (written < 0) {
        return {};
    }
    out.resize(static_cast<size_t>(written));
    return out;
}

bool base64_decode(std::string_view encoded, std::vector<uint8_t>& out) {
    if (encoded.empty()) {
        out.clear();
        return true;
    }
    // Strip ASCII whitespace cleanly.
    std::string clean;
    clean.reserve(encoded.size());
    for (char ch : encoded) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            continue;
        }
        clean.push_back(ch);
    }
    if (clean.empty() || (clean.size() % 4) != 0) {
        return false;
    }
    if (clean.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return false;
    }

    size_t padding = 0;
    if (clean.back() == '=') {
        ++padding;
        if (clean.size() >= 2 && clean[clean.size() - 2] == '=') {
            ++padding;
        }
    }

    std::vector<uint8_t> decoded((clean.size() / 4) * 3, 0);
    const int n = EVP_DecodeBlock(
        decoded.data(),
        reinterpret_cast<const unsigned char*>(clean.data()),
        static_cast<int>(clean.size()));
    if (n < 0) {
        return false;
    }
    const size_t actual = static_cast<size_t>(n);
    if (padding > actual) {
        return false;
    }
    decoded.resize(actual - padding);
    out = std::move(decoded);
    return true;
}

bool rsa_encrypt_pkcs1(
    std::string_view modulus_hex,
    std::string_view exponent_hex,
    std::span<const uint8_t> plaintext,
    std::vector<uint8_t>& out_ciphertext) {
    if (modulus_hex.empty() || exponent_hex.empty()) {
        return false;
    }

    std::string mod_str(modulus_hex);
    std::string exp_str(exponent_hex);

    BIGNUM* raw_n = nullptr;
    BIGNUM* raw_e = nullptr;
    if (BN_hex2bn(&raw_n, mod_str.c_str()) == 0 || !raw_n) {
        return false;
    }
    BnPtr n(raw_n);
    if (BN_hex2bn(&raw_e, exp_str.c_str()) == 0 || !raw_e) {
        return false;
    }
    BnPtr e(raw_e);

    ParamBuildPtr bld(OSSL_PARAM_BLD_new());
    if (!bld) {
        return false;
    }
    if (OSSL_PARAM_BLD_push_BN(bld.get(), OSSL_PKEY_PARAM_RSA_N, n.get()) != 1 ||
        OSSL_PARAM_BLD_push_BN(bld.get(), OSSL_PKEY_PARAM_RSA_E, e.get()) != 1) {
        return false;
    }
    ParamPtr params(OSSL_PARAM_BLD_to_param(bld.get()));
    if (!params) {
        return false;
    }

    EvpPkeyCtxPtr fromdata_ctx(EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr));
    if (!fromdata_ctx || EVP_PKEY_fromdata_init(fromdata_ctx.get()) != 1) {
        return false;
    }
    EVP_PKEY* raw_pkey = nullptr;
    if (EVP_PKEY_fromdata(fromdata_ctx.get(), &raw_pkey, EVP_PKEY_PUBLIC_KEY, params.get()) != 1 || !raw_pkey) {
        return false;
    }
    EvpPkeyPtr pkey(raw_pkey);

    EvpPkeyCtxPtr enc_ctx(EVP_PKEY_CTX_new_from_pkey(nullptr, pkey.get(), nullptr));
    if (!enc_ctx || EVP_PKEY_encrypt_init(enc_ctx.get()) != 1) {
        return false;
    }
    if (EVP_PKEY_CTX_set_rsa_padding(enc_ctx.get(), RSA_PKCS1_PADDING) != 1) {
        return false;
    }

    size_t out_len = 0;
    if (EVP_PKEY_encrypt(enc_ctx.get(), nullptr, &out_len, plaintext.data(), plaintext.size()) != 1) {
        return false;
    }
    std::vector<uint8_t> cipher(out_len);
    if (EVP_PKEY_encrypt(enc_ctx.get(), cipher.data(), &out_len, plaintext.data(), plaintext.size()) != 1) {
        return false;
    }
    cipher.resize(out_len);
    out_ciphertext = std::move(cipher);
    return true;
}

namespace {

bool aes_decrypt_common(
    const EVP_CIPHER* cipher,
    std::span<const uint8_t, 32> key,
    const uint8_t* iv,
    std::span<const uint8_t> ciphertext,
    bool pkcs7_padding,
    std::vector<uint8_t>& out_plaintext) {
    if (!cipher || ciphertext.empty() || (ciphertext.size() % 16) != 0) {
        return false;
    }
    if (ciphertext.size() > static_cast<size_t>(std::numeric_limits<int>::max() - 16)) {
        return false;
    }

    EvpCipherCtxPtr ctx(EVP_CIPHER_CTX_new());
    if (!ctx) {
        return false;
    }
    if (EVP_DecryptInit_ex(ctx.get(), cipher, nullptr, key.data(), iv) != 1) {
        return false;
    }
    EVP_CIPHER_CTX_set_padding(ctx.get(), pkcs7_padding ? 1 : 0);

    std::vector<uint8_t> plain(ciphertext.size() + 16);
    int out_len1 = 0;
    if (EVP_DecryptUpdate(
            ctx.get(),
            plain.data(),
            &out_len1,
            ciphertext.data(),
            static_cast<int>(ciphertext.size())) != 1) {
        return false;
    }
    int out_len2 = 0;
    if (EVP_DecryptFinal_ex(ctx.get(), plain.data() + out_len1, &out_len2) != 1) {
        OPENSSL_cleanse(plain.data(), plain.size());
        return false;
    }
    plain.resize(static_cast<size_t>(out_len1 + out_len2));
    out_plaintext = std::move(plain);
    return true;
}

} // namespace

bool aes_256_cbc_decrypt(
    std::span<const uint8_t, 32> key,
    std::span<const uint8_t, 16> iv,
    std::span<const uint8_t> ciphertext,
    bool pkcs7_padding,
    std::vector<uint8_t>& out_plaintext) {
    return aes_decrypt_common(EVP_aes_256_cbc(), key, iv.data(), ciphertext, pkcs7_padding, out_plaintext);
}

bool aes_256_ecb_decrypt(
    std::span<const uint8_t, 32> key,
    std::span<const uint8_t> ciphertext,
    bool pkcs7_padding,
    std::vector<uint8_t>& out_plaintext) {
    return aes_decrypt_common(EVP_aes_256_ecb(), key, nullptr, ciphertext, pkcs7_padding, out_plaintext);
}

} // namespace readysteam::core
