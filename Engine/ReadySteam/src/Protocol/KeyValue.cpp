// SPDX-License-Identifier: GPL-3.0-only
#include "Protocol/KeyValue.hpp"
#include "Core/StringUtils.hpp"

#include <cctype>
#include <charconv>
#include <cstdlib>
#include <cstring>

namespace readysteam::protocol {

namespace {

constexpr size_t kMaxUnquotedTokenBytes = 1024;
constexpr size_t kMaxTotalNodes = 250000;

bool read_u8(std::span<const uint8_t> data, size_t& offset, uint8_t& out) noexcept {
    if (offset >= data.size()) {
        return false;
    }
    out = data[offset++];
    return true;
}

bool read_cstring(std::span<const uint8_t> data, size_t& offset, std::string& out) {
    const size_t start = offset;
    while (offset < data.size() && data[offset] != 0) {
        ++offset;
    }
    if (offset >= data.size()) {
        return false;
    }
    out.assign(reinterpret_cast<const char*>(data.data() + start), offset - start);
    ++offset; // consume '\0'
    return true;
}

bool read_u32_le(std::span<const uint8_t> data, size_t& offset, uint32_t& out) noexcept {
    if (offset + 4 > data.size()) {
        return false;
    }
    out = static_cast<uint32_t>(data[offset]) |
          (static_cast<uint32_t>(data[offset + 1]) << 8) |
          (static_cast<uint32_t>(data[offset + 2]) << 16) |
          (static_cast<uint32_t>(data[offset + 3]) << 24);
    offset += 4;
    return true;
}

bool read_u64_le(std::span<const uint8_t> data, size_t& offset, uint64_t& out) noexcept {
    if (offset + 8 > data.size()) {
        return false;
    }
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(data[offset + static_cast<size_t>(i)]) << (8 * i);
    }
    offset += 8;
    out = v;
    return true;
}

bool parse_binary_node(
    std::span<const uint8_t> data,
    size_t& offset,
    KeyValue& current,
    KeyValue* parent,
    size_t depth,
    size_t max_depth,
    size_t& node_count) {
    if (depth > max_depth) {
        return false;
    }

    while (true) {
        uint8_t raw_type = 0;
        if (!read_u8(data, offset, raw_type)) {
            return false;
        }
        const auto type = static_cast<KeyValue::Type>(raw_type);
        if (type == KeyValue::Type::End || type == KeyValue::Type::AlternateEnd) {
            break;
        }

        if (++node_count > kMaxTotalNodes) {
            return false;
        }

        if (!read_cstring(data, offset, current.name)) {
            return false;
        }
        current.type = type;
        current.children.clear();

        switch (type) {
            case KeyValue::Type::None: {
                current.value.clear();
                current.has_value = false;
                KeyValue child;
                if (!parse_binary_node(data, offset, child, &current, depth + 1, max_depth, node_count)) {
                    return false;
                }
                break;
            }
            case KeyValue::Type::String: {
                if (!read_cstring(data, offset, current.value)) {
                    return false;
                }
                current.has_value = true;
                break;
            }
            case KeyValue::Type::WideString: {
                // Unsupported in SteamKit Binary KV1.
                return false;
            }
            case KeyValue::Type::Int32:
            case KeyValue::Type::Color:
            case KeyValue::Type::Pointer: {
                uint32_t raw = 0;
                if (!read_u32_le(data, offset, raw)) {
                    return false;
                }
                current.value = std::to_string(static_cast<int32_t>(raw));
                current.has_value = true;
                break;
            }
            case KeyValue::Type::UInt64: {
                uint64_t raw = 0;
                if (!read_u64_le(data, offset, raw)) {
                    return false;
                }
                current.value = std::to_string(raw);
                current.has_value = true;
                break;
            }
            case KeyValue::Type::Int64: {
                uint64_t raw = 0;
                if (!read_u64_le(data, offset, raw)) {
                    return false;
                }
                current.value = std::to_string(static_cast<int64_t>(raw));
                current.has_value = true;
                break;
            }
            case KeyValue::Type::Float32: {
                uint32_t raw = 0;
                if (!read_u32_le(data, offset, raw)) {
                    return false;
                }
                float f = 0.0f;
                std::memcpy(&f, &raw, sizeof(f));
                current.value = std::to_string(f);
                current.has_value = true;
                break;
            }
            default:
                return false;
        }

        if (parent) {
            parent->children.push_back(std::move(current));
            current = KeyValue{};
        } else {
            // Top-level node parsed; expect End byte next iteration.
            KeyValue next_unused;
            current = std::move(next_unused);
        }
    }

    return true;
}

// Wait: for top-level node when parent == nullptr, preserve `out`!
bool parse_binary_root(
    std::span<const uint8_t> data,
    KeyValue& out,
    size_t max_depth) {
    size_t offset = 0;
    size_t node_count = 0;
    uint8_t raw_type = 0;
    if (!read_u8(data, offset, raw_type)) {
        return false;
    }
    const auto type = static_cast<KeyValue::Type>(raw_type);
    if (type == KeyValue::Type::End || type == KeyValue::Type::AlternateEnd) {
        out = KeyValue{};
        return true;
    }
    if (type != KeyValue::Type::None) {
        return false;
    }
    KeyValue root;
    root.type = KeyValue::Type::None;
    if (!read_cstring(data, offset, root.name)) {
        return false;
    }
    ++node_count;
    KeyValue first_child;
    if (!parse_binary_node(data, offset, first_child, &root, 1, max_depth, node_count)) {
        return false;
    }
    // Consume trailing outer End byte if present (SteamKit writes outer 0x08).
    uint8_t trailing = 0;
    if (!read_u8(data, offset, trailing) ||
        (static_cast<KeyValue::Type>(trailing) != KeyValue::Type::End &&
         static_cast<KeyValue::Type>(trailing) != KeyValue::Type::AlternateEnd)) {
        return false;
    }
    out = std::move(root);
    return true;
}

void write_cstring(std::vector<uint8_t>& out, std::string_view s) {
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(s.data()), reinterpret_cast<const uint8_t*>(s.data()) + s.size());
    out.push_back(0);
}

bool serialize_binary_node(
    const KeyValue& node,
    std::vector<uint8_t>& out,
    size_t depth,
    size_t max_depth) {
    if (depth > max_depth) {
        return false;
    }
    if (!node.children.empty() || !node.has_value) {
        out.push_back(static_cast<uint8_t>(KeyValue::Type::None));
        write_cstring(out, node.name);
        for (const auto& child : node.children) {
            if (!serialize_binary_node(child, out, depth + 1, max_depth)) {
                return false;
            }
        }
        out.push_back(static_cast<uint8_t>(KeyValue::Type::End));
        return true;
    }

    out.push_back(static_cast<uint8_t>(KeyValue::Type::String));
    write_cstring(out, node.name);
    write_cstring(out, node.value);
    return true;
}

class TextVdfParser final {
public:
    TextVdfParser(std::string_view input, size_t max_depth)
        : input_(input), max_depth_(max_depth) {
        // Strip UTF-8 BOM if present.
        if (input_.size() >= 3 &&
            static_cast<uint8_t>(input_[0]) == 0xEF &&
            static_cast<uint8_t>(input_[1]) == 0xBB &&
            static_cast<uint8_t>(input_[2]) == 0xBF) {
            pos_ = 3;
        }
    }

    bool parse(KeyValue& out) {
        KeyValue root;
        bool has_root = false;

        while (true) {
            Token tok;
            if (!read_token(tok)) {
                return false;
            }
            if (tok.eof) {
                break;
            }
            if (!has_root) {
                root.name = std::move(tok.text);
                root.type = KeyValue::Type::None;
                has_root = true;

                Token next;
                if (!read_token(next) || next.eof) {
                    return false;
                }
                if (next.is_conditional) {
                    if (!read_token(next) || next.eof) {
                        return false;
                    }
                }
                if (next.is_quoted || next.text != "{") {
                    return false;
                }
                if (!parse_section(root, 1)) {
                    return false;
                }
            } else {
                // Additional top-level sections (rare in PICS/VDF): attach as sibling under synthetic or keep first?
                // SteamKit KVTextReader attaches additional root siblings or overwrites. Keep additional sections if needed.
                KeyValue sibling(std::move(tok.text));
                Token next;
                if (!read_token(next) || next.eof) {
                    return false;
                }
                if (next.is_conditional) {
                    if (!read_token(next) || next.eof) {
                        return false;
                    }
                }
                if (next.is_quoted || next.text != "{") {
                    return false;
                }
                if (!parse_section(sibling, 1)) {
                    return false;
                }
                root.children.push_back(std::move(sibling));
            }
        }

        if (!has_root) {
            return false;
        }
        out = std::move(root);
        return true;
    }

private:
    struct Token {
        std::string text;
        bool is_quoted{false};
        bool is_conditional{false};
        bool eof{false};
    };

    void skip_ws_and_comments() noexcept {
        while (pos_ < input_.size()) {
            while (pos_ < input_.size() &&
                   std::isspace(static_cast<unsigned char>(input_[pos_]))) {
                ++pos_;
            }
            if (pos_ < input_.size() && input_[pos_] == '/') {
                // Valve VDF treats single '/' or '//' as line comment.
                while (pos_ < input_.size() && input_[pos_] != '\n') {
                    ++pos_;
                }
                continue;
            }
            break;
        }
    }

    bool read_token(Token& out) {
        out = Token{};
        skip_ws_and_comments();
        if (pos_ >= input_.size()) {
            out.eof = true;
            return true;
        }

        const char c = input_[pos_];
        if (c == '"') {
            out.is_quoted = true;
            ++pos_;
            while (pos_ < input_.size()) {
                const char ch = input_[pos_];
                if (ch == '\\') {
                    ++pos_;
                    if (pos_ >= input_.size()) {
                        return false;
                    }
                    const char esc = input_[pos_++];
                    switch (esc) {
                        case '\\': out.text.push_back('\\'); break;
                        case 'n': out.text.push_back('\n'); break;
                        case 'r': out.text.push_back('\r'); break;
                        case 't': out.text.push_back('\t'); break;
                        case '"': out.text.push_back('"'); break;
                        default: out.text.push_back(esc); break;
                    }
                    continue;
                }
                if (ch == '"') {
                    ++pos_;
                    return true;
                }
                out.text.push_back(ch);
                ++pos_;
            }
            return false; // unterminated quote
        }

        if (c == '{' || c == '}') {
            out.text.push_back(c);
            ++pos_;
            return true;
        }

        bool cond_start = false;
        while (pos_ < input_.size()) {
            const char ch = input_[pos_];
            if (ch == '"' || ch == '{' || ch == '}' ||
                std::isspace(static_cast<unsigned char>(ch))) {
                break;
            }
            if (ch == '[') {
                cond_start = true;
            } else if (ch == ']' && cond_start) {
                out.is_conditional = true;
            }
            if (out.text.size() >= kMaxUnquotedTokenBytes) {
                return false;
            }
            out.text.push_back(ch);
            ++pos_;
        }
        return true;
    }

    bool parse_section(KeyValue& section, size_t depth) {
        if (depth > max_depth_) {
            return false;
        }
        while (true) {
            Token key_tok;
            if (!read_token(key_tok) || key_tok.eof) {
                return false; // missing '}'
            }
            if (!key_tok.is_quoted && key_tok.text == "}") {
                return true;
            }

            if (++node_count_ > kMaxTotalNodes) {
                return false;
            }

            KeyValue child(std::move(key_tok.text));

            Token val_tok;
            if (!read_token(val_tok) || val_tok.eof) {
                return false;
            }
            if (!val_tok.is_quoted && val_tok.text == "}") {
                // Unexpected '}' after key without value
                return false;
            }
            if (val_tok.is_conditional) {
                // Conditional immediately after key -> read '{' or value
                if (!read_token(val_tok) || val_tok.eof) {
                    return false;
                }
            }

            if (!val_tok.is_quoted && val_tok.text == "{") {
                child.type = KeyValue::Type::None;
                child.has_value = false;
                if (!parse_section(child, depth + 1)) {
                    return false;
                }
            } else {
                child.value = std::move(val_tok.text);
                child.has_value = true;
                child.type = KeyValue::Type::String;

                // Optional trailing conditional after scalar value, e.g. "key" "val" [$WIN32]
                const size_t saved = pos_;
                Token maybe_cond;
                if (!read_token(maybe_cond)) {
                    return false;
                }
                if (!maybe_cond.is_conditional) {
                    pos_ = saved;
                }
            }

            section.children.push_back(std::move(child));
        }
    }

    std::string_view input_;
    size_t pos_{0};
    size_t max_depth_;
    size_t node_count_{0};
};

void append_escaped_vdf(std::string& out, std::string_view s) {
    out.push_back('"');
    for (char ch : s) {
        switch (ch) {
            case '\\': out.append("\\\\"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            case '"': out.append("\\\""); break;
            default: out.push_back(ch); break;
        }
    }
    out.push_back('"');
}

bool serialize_text_node(
    const KeyValue& node,
    std::string& out,
    size_t indent,
    size_t max_depth) {
    if (indent > max_depth) {
        return false;
    }
    out.append(indent, '\t');
    append_escaped_vdf(out, node.name);

    if (!node.children.empty() || !node.has_value) {
        out.push_back('\n');
        out.append(indent, '\t');
        out.append("{\n");
        for (const auto& child : node.children) {
            if (!serialize_text_node(child, out, indent + 1, max_depth)) {
                return false;
            }
        }
        out.append(indent, '\t');
        out.append("}\n");
    } else {
        out.append("\t\t");
        append_escaped_vdf(out, node.value);
        out.push_back('\n');
    }
    return true;
}

} // namespace

const KeyValue& KeyValue::invalid() noexcept {
    static const KeyValue kInvalid;
    return kInvalid;
}

const KeyValue* KeyValue::find_child(std::string_view key) const noexcept {
    for (const auto& child : children) {
        if (core::ascii_iequals(child.name, key)) {
            return &child;
        }
    }
    return nullptr;
}

KeyValue* KeyValue::find_child_mut(std::string_view key) noexcept {
    for (auto& child : children) {
        if (core::ascii_iequals(child.name, key)) {
            return &child;
        }
    }
    return nullptr;
}

const KeyValue& KeyValue::operator[](std::string_view key) const noexcept {
    if (const KeyValue* found = find_child(key)) {
        return *found;
    }
    return invalid();
}

KeyValue& KeyValue::get_or_create(std::string_view key) {
    if (KeyValue* found = find_child_mut(key)) {
        return *found;
    }
    children.emplace_back(std::string(key));
    return children.back();
}

std::string KeyValue::as_string(std::string_view default_val) const {
    if (!is_valid() || !has_value) {
        return std::string(default_val);
    }
    return value;
}

int32_t KeyValue::as_int(int32_t default_val) const noexcept {
    if (!is_valid() || !has_value) {
        return default_val;
    }
    int32_t v = 0;
    const auto* begin = value.data();
    const auto* end = begin + value.size();
    auto [ptr, ec] = std::from_chars(begin, end, v);
    if (ec != std::errc{} || ptr != end) {
        return default_val;
    }
    return v;
}

uint32_t KeyValue::as_uint(uint32_t default_val) const noexcept {
    if (!is_valid() || !has_value) {
        return default_val;
    }
    uint32_t v = 0;
    const auto* begin = value.data();
    const auto* end = begin + value.size();
    auto [ptr, ec] = std::from_chars(begin, end, v);
    if (ec != std::errc{} || ptr != end) {
        return default_val;
    }
    return v;
}

int64_t KeyValue::as_int64(int64_t default_val) const noexcept {
    if (!is_valid() || !has_value) {
        return default_val;
    }
    int64_t v = 0;
    const auto* begin = value.data();
    const auto* end = begin + value.size();
    auto [ptr, ec] = std::from_chars(begin, end, v);
    if (ec != std::errc{} || ptr != end) {
        return default_val;
    }
    return v;
}

uint64_t KeyValue::as_uint64(uint64_t default_val) const noexcept {
    if (!is_valid() || !has_value) {
        return default_val;
    }
    uint64_t v = 0;
    const auto* begin = value.data();
    const auto* end = begin + value.size();
    auto [ptr, ec] = std::from_chars(begin, end, v);
    if (ec != std::errc{} || ptr != end) {
        return default_val;
    }
    return v;
}

float KeyValue::as_float(float default_val) const noexcept {
    if (!is_valid() || !has_value || value.empty()) {
        return default_val;
    }
    char* end = nullptr;
    const float v = std::strtof(value.c_str(), &end);
    if (end == value.c_str() || *end != '\0') {
        return default_val;
    }
    return v;
}

bool KeyValue::as_bool(bool default_val) const noexcept {
    if (!is_valid() || !has_value) {
        return default_val;
    }
    int32_t v = 0;
    const auto* begin = value.data();
    const auto* end = begin + value.size();
    auto [ptr, ec] = std::from_chars(begin, end, v);
    if (ec != std::errc{} || ptr != end) {
        return default_val;
    }
    return v != 0;
}

bool KeyValue::parse_binary(
    std::span<const uint8_t> data,
    KeyValue& out,
    size_t max_depth) {
    if (data.empty() || max_depth == 0 || max_depth > kDefaultMaxDepth) {
        return false;
    }
    return parse_binary_root(data, out, max_depth);
}

bool KeyValue::serialize_binary(
    std::vector<uint8_t>& out,
    size_t max_depth) const {
    if (max_depth == 0 || max_depth > kDefaultMaxDepth) {
        return false;
    }
    std::vector<uint8_t> buf;
    if (!serialize_binary_node(*this, buf, 0, max_depth)) {
        return false;
    }
    buf.push_back(static_cast<uint8_t>(Type::End));
    out = std::move(buf);
    return true;
}

bool KeyValue::parse_text(
    std::string_view text,
    KeyValue& out,
    size_t max_depth) {
    if (text.empty() || max_depth == 0 || max_depth > kDefaultMaxDepth) {
        return false;
    }
    TextVdfParser parser(text, max_depth);
    return parser.parse(out);
}

bool KeyValue::serialize_text(
    std::string& out,
    size_t max_depth) const {
    if (max_depth == 0 || max_depth > kDefaultMaxDepth) {
        return false;
    }
    std::string buf;
    if (!serialize_text_node(*this, buf, 0, max_depth)) {
        return false;
    }
    out = std::move(buf);
    return true;
}

} // namespace readysteam::protocol
