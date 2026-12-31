// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/StringUtils.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace readysteam::transport::ipc {

inline constexpr uint32_t kMaxIpcStringBytes = 65536;

class BinaryWriter final {
public:
    void write_u8(uint8_t v) { buf_.push_back(v); }

    void write_bool(bool v) { write_u8(v ? 1u : 0u); }

    void write_u32(uint32_t v) {
        buf_.push_back(static_cast<uint8_t>(v & 0xFFu));
        buf_.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        buf_.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        buf_.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    }

    void write_u64(uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            buf_.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
        }
    }

    void write_i64(int64_t v) {
        uint64_t u = 0;
        std::memcpy(&u, &v, sizeof(u));
        write_u64(u);
    }

    void write_f64(double v) {
        uint64_t u = 0;
        std::memcpy(&u, &v, sizeof(u));
        write_u64(u);
    }

    void write_str(std::string_view s) {
        const size_t clamped = std::min<size_t>(s.size(), kMaxIpcStringBytes);
        write_u32(static_cast<uint32_t>(clamped));
        if (clamped > 0) {
            buf_.insert(buf_.end(), s.begin(), s.begin() + static_cast<std::ptrdiff_t>(clamped));
        }
    }

    void write_cstr(const char* s) {
        write_str(s ? std::string_view(s) : std::string_view{});
    }

    std::vector<uint8_t> take() { return std::move(buf_); }
    const std::vector<uint8_t>& data() const noexcept { return buf_; }

private:
    std::vector<uint8_t> buf_;
};

class BinaryReader final {
public:
    explicit BinaryReader(std::span<const uint8_t> data) noexcept : data_(data) {}

    bool read_u8(uint8_t& out) noexcept {
        if (pos_ + 1 > data_.size()) return false;
        out = data_[pos_++];
        return true;
    }

    bool read_bool(bool& out) noexcept {
        uint8_t v = 0;
        if (!read_u8(v) || v > 1u) return false;
        out = (v != 0);
        return true;
    }

    bool read_u32(uint32_t& out) noexcept {
        if (pos_ + 4 > data_.size()) return false;
        out = static_cast<uint32_t>(data_[pos_]) |
              (static_cast<uint32_t>(data_[pos_ + 1]) << 8) |
              (static_cast<uint32_t>(data_[pos_ + 2]) << 16) |
              (static_cast<uint32_t>(data_[pos_ + 3]) << 24);
        pos_ += 4;
        return true;
    }

    bool read_u64(uint64_t& out) noexcept {
        if (pos_ + 8 > data_.size()) return false;
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) {
            v |= static_cast<uint64_t>(data_[pos_ + static_cast<size_t>(i)]) << (8 * i);
        }
        pos_ += 8;
        out = v;
        return true;
    }

    bool read_i64(int64_t& out) noexcept {
        uint64_t u = 0;
        if (!read_u64(u)) return false;
        std::memcpy(&out, &u, sizeof(out));
        return true;
    }

    bool read_f64(double& out) noexcept {
        uint64_t u = 0;
        if (!read_u64(u)) return false;
        std::memcpy(&out, &u, sizeof(out));
        return true;
    }

    bool read_str(std::string& out) {
        uint32_t len = 0;
        if (!read_u32(len) || len > kMaxIpcStringBytes || pos_ + len > data_.size()) {
            return false;
        }
        if (len > 0) {
            out.assign(reinterpret_cast<const char*>(data_.data() + pos_), len);
            pos_ += len;
        } else {
            out.clear();
        }
        return true;
    }

    template <size_t N>
    bool read_fixed_cstr(char (&dst)[N]) {
        std::string s;
        if (!read_str(s) || s.size() >= N || s.find('\0') != s.npos) return false;
        core::copy_bounded(dst, s);
        return true;
    }

    bool at_end() const noexcept { return pos_ == data_.size(); }

private:
    std::span<const uint8_t> data_;
    size_t pos_{0};
};

} // namespace readysteam::transport::ipc
