// SPDX-License-Identifier: GPL-3.0-only
#include "Core/Logging.hpp"

#include <algorithm>
#include <array>
#include <cctype>

namespace readysteam::core {

namespace {

constexpr size_t kMaxLogMessageBytes = 2048;

bool is_ident_char(char c) noexcept {
    const unsigned char uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || c == '_' || c == '-' || c == '.';
}

bool is_url_delimiter(char c) noexcept {
    return c == ' ' || c == '\t' || c == ',' ||
           c == ')' || c == ']' || c == '}' || c == '>' ||
           c == '"' || c == '\'' || c == '\r' || c == '\n';
}

bool is_value_delimiter(char c) noexcept {
    return c == ' ' || c == '\t' || c == ',' || c == ';' || c == '&' ||
           c == ')' || c == ']' || c == '}' || c == '\r' || c == '\n';
}

bool is_jwt_char(char c) noexcept {
    const unsigned char uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || c == '_' || c == '-' || c == '.';
}

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

} // namespace

void Logger::configure(rs_log_level_t level, rs_log_callback_t callback, void* user_data) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    level_.store(level, std::memory_order_release);
    callback_ = callback;
    user_data_ = user_data;
}

void Logger::set_level(rs_log_level_t level) noexcept {
    level_.store(level, std::memory_order_release);
}

rs_log_level_t Logger::level() const noexcept {
    return level_.load(std::memory_order_acquire);
}

void Logger::log(rs_log_level_t msg_level, std::string_view subsystem, std::string_view message) const noexcept {
    if (msg_level == RS_LOG_NONE || msg_level > level_.load(std::memory_order_acquire)) {
        return;
    }

    rs_log_callback_t cb = nullptr;
    void* ud = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cb = callback_;
        ud = user_data_;
    }
    if (!cb) {
        return;
    }

    try {
        std::string safe_sub(subsystem.empty() ? std::string_view("ReadySteam") : subsystem.substr(0, 64));
        for (char& ch : safe_sub) {
            if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7F) {
                ch = '_';
            }
        }
        std::string safe_msg = redact_message(message);
        cb(msg_level, safe_sub.c_str(), safe_msg.c_str(), ud);
    } catch (...) {
        // Never allow logging to throw across noexcept boundaries.
    }
}

std::string Logger::redact_url(std::string_view url) {
    std::string out;
    out.reserve(url.size());

    const size_t scheme_pos = url.find("://");
    size_t pos = 0;
    if (scheme_pos != std::string_view::npos) {
        out.append(url.substr(0, scheme_pos + 3));
        pos = scheme_pos + 3;
        const size_t slash_pos = url.find('/', pos);
        const size_t auth_end = (slash_pos == std::string_view::npos) ? url.size() : slash_pos;
        const size_t at_pos = url.find('@', pos);
        if (at_pos != std::string_view::npos && at_pos < auth_end) {
            out.append("[REDACTED]@");
            pos = at_pos + 1;
        }
    }

    const size_t query_pos = url.find('?', pos);
    const size_t frag_pos = url.find('#', pos);
    const size_t cut_pos = std::min(query_pos, frag_pos);
    if (cut_pos != std::string_view::npos) {
        out.append(url.substr(pos, cut_pos - pos));
        if (query_pos != std::string_view::npos && query_pos == cut_pos) {
            out.append("?[REDACTED]");
        } else {
            out.append("#[REDACTED]");
        }
    } else {
        out.append(url.substr(pos));
    }
    return out;
}

std::string Logger::redact_message(std::string_view message) {
    if (message.size() > kMaxLogMessageBytes) {
        message = message.substr(0, kMaxLogMessageBytes);
    }

    std::string raw(message);
    for (char& ch : raw) {
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            ch = ' ';
        } else if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7F) {
            ch = '?';
        }
    }

    // Step 1: Strip URL query strings, fragments, and userinfo from any http(s)/ws(s) URLs.
    {
        std::string url_scrubbed;
        url_scrubbed.reserve(raw.size());
        size_t pos = 0;
        while (pos < raw.size()) {
            size_t found = std::string::npos;
            for (std::string_view scheme : {"https://", "http://", "wss://", "ws://"}) {
                size_t p = raw.find(scheme, pos);
                if (p != std::string::npos && (found == std::string::npos || p < found)) {
                    found = p;
                }
            }
            if (found == std::string::npos) {
                url_scrubbed.append(raw, pos, raw.size() - pos);
                break;
            }
            url_scrubbed.append(raw, pos, found - pos);
            size_t url_end = found;
            while (url_end < raw.size() && !is_url_delimiter(raw[url_end])) {
                ++url_end;
            }
            url_scrubbed.append(redact_url(std::string_view(raw).substr(found, url_end - found)));
            pos = url_end;
        }
        raw = std::move(url_scrubbed);
    }

    // Step 2: Redact JWTs (eyJ...).
    {
        std::string jwt_scrubbed;
        jwt_scrubbed.reserve(raw.size());
        size_t pos = 0;
        while (pos < raw.size()) {
            size_t p = raw.find("eyJ", pos);
            if (p == std::string::npos) {
                jwt_scrubbed.append(raw, pos, raw.size() - pos);
                break;
            }
            if (p > 0 && is_ident_char(raw[p - 1])) {
                jwt_scrubbed.append(raw, pos, (p + 3) - pos);
                pos = p + 3;
                continue;
            }
            size_t end = p + 3;
            int dots = 0;
            while (end < raw.size() && is_jwt_char(raw[end])) {
                if (raw[end] == '.') ++dots;
                ++end;
            }
            if (dots >= 2 && (end - p) >= 16) {
                jwt_scrubbed.append(raw, pos, p - pos);
                jwt_scrubbed.append("[REDACTED_JWT]");
                pos = end;
            } else {
                jwt_scrubbed.append(raw, pos, (p + 3) - pos);
                pos = p + 3;
            }
        }
        raw = std::move(jwt_scrubbed);
    }

    // Step 3: Redact sensitive key=value / key: value / "key":"value" pairs.
    static constexpr std::array<std::string_view, 17> kSensitiveKeys = {
        "refresh_token",
        "access_token",
        "password",
        "passwd",
        "secret",
        "token",
        "authorization",
        "cookie",
        "set-cookie",
        "steamloginsecure",
        "webapi_key",
        "guard_code",
        "two_factor_code",
        "auth_code",
        "depot_key",
        "ticket",
        "rdyauth1",
    };

    const std::string lower = ascii_lower(raw);
    std::string out;
    out.reserve(raw.size());
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t best_pos = std::string::npos;
        size_t best_len = 0;
        for (std::string_view key : kSensitiveKeys) {
            size_t p = lower.find(key, pos);
            if (p != std::string::npos && (best_pos == std::string::npos || p < best_pos)) {
                best_pos = p;
                best_len = key.size();
            }
        }
        if (best_pos == std::string::npos) {
            out.append(raw, pos, raw.size() - pos);
            break;
        }
        // Check word boundary before key.
        if (best_pos > 0 && is_ident_char(raw[best_pos - 1]) && raw[best_pos - 1] != '"') {
            out.append(raw, pos, (best_pos + best_len) - pos);
            pos = best_pos + best_len;
            continue;
        }
        size_t after = best_pos + best_len;
        // Skip optional closing quote.
        if (after < raw.size() && (raw[after] == '"' || raw[after] == '\'')) {
            ++after;
        }
        while (after < raw.size() && raw[after] == ' ') {
            ++after;
        }
        if (after >= raw.size() || (raw[after] != '=' && raw[after] != ':')) {
            out.append(raw, pos, (best_pos + best_len) - pos);
            pos = best_pos + best_len;
            continue;
        }
        ++after; // skip '=' or ':'
        while (after < raw.size() && raw[after] == ' ') {
            ++after;
        }
        out.append(raw, pos, after - pos);
        if (after < raw.size() && (raw[after] == '"' || raw[after] == '\'')) {
            const char quote = raw[after];
            out.push_back(quote);
            out.append("[REDACTED]");
            size_t end = after + 1;
            while (end < raw.size() && raw[end] != quote) {
                ++end;
            }
            if (end < raw.size()) {
                out.push_back(quote);
                pos = end + 1;
            } else {
                pos = end;
            }
        } else if (raw.compare(after, 9, "[REDACTED") == 0) {
            out.append("[REDACTED]");
            size_t end = after;
            while (end < raw.size() && raw[end] != ']') {
                ++end;
            }
            if (end < raw.size()) {
                ++end;
            }
            pos = end;
        } else {
            out.append("[REDACTED]");
            size_t end = after;
            while (end < raw.size() && !is_value_delimiter(raw[end])) {
                ++end;
            }
            pos = end;
        }
    }

    if (out.size() > kMaxLogMessageBytes) {
        out.resize(kMaxLogMessageBytes);
    }
    return out;
}

} // namespace readysteam::core
