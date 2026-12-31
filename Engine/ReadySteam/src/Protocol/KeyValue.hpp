// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace readysteam::protocol {

class KeyValue final {
public:
    enum class Type : uint8_t {
        None = 0,
        String = 1,
        Int32 = 2,
        Float32 = 3,
        Pointer = 4,
        WideString = 5,
        Color = 6,
        UInt64 = 7,
        End = 8,
        Int64 = 10,
        AlternateEnd = 11,
    };

    static constexpr size_t kDefaultMaxDepth = 64;

    KeyValue() = default;
    explicit KeyValue(std::string key_name) : name(std::move(key_name)) {}
    KeyValue(std::string key_name, std::string key_value)
        : name(std::move(key_name)), value(std::move(key_value)), has_value(true), type(Type::String) {}

    static const KeyValue& invalid() noexcept;
    bool is_valid() const noexcept { return this != &invalid(); }

    const KeyValue* find_child(std::string_view key) const noexcept;
    KeyValue* find_child_mut(std::string_view key) noexcept;
    const KeyValue& operator[](std::string_view key) const noexcept;
    KeyValue& get_or_create(std::string_view key);

    std::string as_string(std::string_view default_val = {}) const;
    int32_t as_int(int32_t default_val = 0) const noexcept;
    uint32_t as_uint(uint32_t default_val = 0) const noexcept;
    int64_t as_int64(int64_t default_val = 0) const noexcept;
    uint64_t as_uint64(uint64_t default_val = 0) const noexcept;
    float as_float(float default_val = 0.0f) const noexcept;
    bool as_bool(bool default_val = false) const noexcept;

    static bool parse_binary(
        std::span<const uint8_t> data,
        KeyValue& out,
        size_t max_depth = kDefaultMaxDepth);

    bool serialize_binary(
        std::vector<uint8_t>& out,
        size_t max_depth = kDefaultMaxDepth) const;

    static bool parse_text(
        std::string_view text,
        KeyValue& out,
        size_t max_depth = kDefaultMaxDepth);

    bool serialize_text(
        std::string& out,
        size_t max_depth = kDefaultMaxDepth) const;

    std::string name;
    std::string value;
    bool has_value{false};
    Type type{Type::None};
    std::vector<KeyValue> children;
};

} // namespace readysteam::protocol
