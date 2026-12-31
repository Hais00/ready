// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace readysteam::core {

class SecretBuffer final {
public:
    SecretBuffer() = default;
    explicit SecretBuffer(size_t size);
    explicit SecretBuffer(std::span<const uint8_t> bytes);
    explicit SecretBuffer(std::string_view utf8);
    ~SecretBuffer();

    SecretBuffer(const SecretBuffer& other);
    SecretBuffer& operator=(const SecretBuffer& other);
    SecretBuffer(SecretBuffer&& other) noexcept;
    SecretBuffer& operator=(SecretBuffer&& other) noexcept;

    void clear() noexcept;
    void assign(std::span<const uint8_t> bytes);
    void assign(std::string_view utf8);
    void resize(size_t new_size);

    uint8_t* data() noexcept { return data_.data(); }
    const uint8_t* data() const noexcept { return data_.data(); }
    size_t size() const noexcept { return data_.size(); }
    bool empty() const noexcept { return data_.empty(); }

    std::span<uint8_t> span() noexcept { return data_; }
    std::span<const uint8_t> span() const noexcept { return data_; }
    std::string_view as_string_view() const noexcept {
        return {reinterpret_cast<const char*>(data_.data()), data_.size()};
    }

private:
    void cleanse() noexcept;
    std::vector<uint8_t> data_;
};

bool random_bytes(std::span<uint8_t> out) noexcept;

bool sha1(std::span<const uint8_t> data, std::array<uint8_t, 20>& out_digest) noexcept;
bool sha256(std::span<const uint8_t> data, std::array<uint8_t, 32>& out_digest) noexcept;
bool hmac_sha256(
    std::span<const uint8_t> key,
    std::span<const uint8_t> data,
    std::array<uint8_t, 32>& out_mac) noexcept;

bool constant_time_equal(std::span<const uint8_t> a, std::span<const uint8_t> b) noexcept;

std::string base64_encode(std::span<const uint8_t> data);
bool base64_decode(std::string_view encoded, std::vector<uint8_t>& out);

bool rsa_encrypt_pkcs1(
    std::string_view modulus_hex,
    std::string_view exponent_hex,
    std::span<const uint8_t> plaintext,
    std::vector<uint8_t>& out_ciphertext);

bool aes_256_cbc_decrypt(
    std::span<const uint8_t, 32> key,
    std::span<const uint8_t, 16> iv,
    std::span<const uint8_t> ciphertext,
    bool pkcs7_padding,
    std::vector<uint8_t>& out_plaintext);

bool aes_256_ecb_decrypt(
    std::span<const uint8_t, 32> key,
    std::span<const uint8_t> ciphertext,
    bool pkcs7_padding,
    std::vector<uint8_t>& out_plaintext);

} // namespace readysteam::core
