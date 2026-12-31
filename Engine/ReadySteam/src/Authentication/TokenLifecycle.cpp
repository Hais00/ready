// SPDX-License-Identifier: GPL-3.0-only
#include "Authentication/TokenLifecycle.hpp"

#include "Core/StringUtils.hpp"

#include <nlohmann/json.hpp>
#include <openssl/crypto.h>

#include <algorithm>
#include <charconv>
#include <limits>

namespace readysteam::auth {

namespace {

bool is_base64url_char(char ch) noexcept {
    const unsigned char c = static_cast<unsigned char>(ch);
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '-' || c == '_';
}

bool parse_u64_strict(std::string_view text, uint64_t& out_val) noexcept {
    if (text.empty()) {
        return false;
    }
    uint64_t val = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), val);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        return false;
    }
    out_val = val;
    return true;
}

bool extract_int64_claim(const nlohmann::json& obj, const char* key, int64_t& out) noexcept {
    auto it = obj.find(key);
    if (it == obj.end()) {
        return false;
    }
    if (it->is_number_integer()) {
        out = it->get<int64_t>();
        return true;
    }
    if (it->is_number_unsigned()) {
        const uint64_t u = it->get<uint64_t>();
        if (u <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            out = static_cast<int64_t>(u);
            return true;
        }
    }
    return false;
}

} // namespace

bool TokenLifecycle::base64url_decode(std::string_view input, std::vector<uint8_t>& out) {
    out.clear();
    if (input.empty() || input.size() > 65536) {
        return false;
    }

    // Strip optional trailing '=' padding only if valid, otherwise decode unpadded base64url.
    size_t unpadded_len = input.size();
    while (unpadded_len > 0 && input[unpadded_len - 1] == '=') {
        --unpadded_len;
    }
    if (input.size() - unpadded_len > 2 || unpadded_len == 0) {
        return false;
    }
    if ((unpadded_len % 4) == 1) {
        return false;
    }

    std::string standard;
    standard.reserve(unpadded_len + 3);
    for (size_t i = 0; i < unpadded_len; ++i) {
        const char ch = input[i];
        if (!is_base64url_char(ch)) {
            return false;
        }
        if (ch == '-') {
            standard.push_back('+');
        } else if (ch == '_') {
            standard.push_back('/');
        } else {
            standard.push_back(ch);
        }
    }
    while ((standard.size() % 4) != 0) {
        standard.push_back('=');
    }

    const bool ok = core::base64_decode(standard, out);
    if (!standard.empty()) {
        OPENSSL_cleanse(standard.data(), standard.size());
    }
    return ok;
}

bool TokenLifecycle::inspect_jwt(
    std::string_view token,
    JwtClaims& out_claims,
    const core::Logger* logger) {
    out_claims = JwtClaims{};

    if (token.empty() || token.size() > 16384) {
        if (logger) {
            logger->warn("TokenLifecycle", "Rejected JWT with invalid length");
        }
        return false;
    }

    const size_t dot1 = token.find('.');
    if (dot1 == std::string_view::npos || dot1 == 0) {
        if (logger) {
            logger->warn("TokenLifecycle", "Rejected malformed JWT (missing header separator)");
        }
        return false;
    }
    const size_t dot2 = token.find('.', dot1 + 1);
    if (dot2 == std::string_view::npos || dot2 == dot1 + 1) {
        if (logger) {
            logger->warn("TokenLifecycle", "Rejected malformed JWT (missing payload separator)");
        }
        return false;
    }
    if (token.find('.', dot2 + 1) != std::string_view::npos || dot2 + 1 >= token.size()) {
        if (logger) {
            logger->warn("TokenLifecycle", "Rejected malformed JWT (invalid segment count)");
        }
        return false;
    }

    const std::string_view hdr_b64 = token.substr(0, dot1);
    const std::string_view pay_b64 = token.substr(dot1 + 1, dot2 - (dot1 + 1));
    const std::string_view sig_b64 = token.substr(dot2 + 1);

    std::vector<uint8_t> hdr_bytes;
    std::vector<uint8_t> pay_bytes;
    std::vector<uint8_t> sig_bytes;
    auto cleanse_all = [&]() {
        if (!hdr_bytes.empty()) OPENSSL_cleanse(hdr_bytes.data(), hdr_bytes.size());
        if (!pay_bytes.empty()) OPENSSL_cleanse(pay_bytes.data(), pay_bytes.size());
        if (!sig_bytes.empty()) OPENSSL_cleanse(sig_bytes.data(), sig_bytes.size());
    };

    if (!base64url_decode(hdr_b64, hdr_bytes) ||
        !base64url_decode(pay_b64, pay_bytes) ||
        !base64url_decode(sig_b64, sig_bytes)) {
        cleanse_all();
        if (logger) {
            logger->warn("TokenLifecycle", "Rejected JWT with invalid base64url segment");
        }
        return false;
    }

    const auto hdr_json = nlohmann::json::parse(hdr_bytes.begin(), hdr_bytes.end(), nullptr, false);
    const auto pay_json = nlohmann::json::parse(pay_bytes.begin(), pay_bytes.end(), nullptr, false);
    cleanse_all();

    if (hdr_json.is_discarded() || !hdr_json.is_object() ||
        pay_json.is_discarded() || !pay_json.is_object()) {
        if (logger) {
            logger->warn("TokenLifecycle", "Rejected JWT with non-JSON header/payload");
        }
        return false;
    }

    JwtClaims claims;
    claims.valid = true;

    if (auto it = pay_json.find("sub"); it != pay_json.end() && it->is_string()) {
        claims.sub = it->get<std::string>();
        uint64_t parsed_sid = 0;
        if (parse_u64_strict(claims.sub, parsed_sid) &&
            core::is_valid_individual_steam_id(parsed_sid)) {
            claims.steam_id = parsed_sid;
        }
    }
    if (auto it = pay_json.find("iss"); it != pay_json.end() && it->is_string()) {
        claims.iss = it->get<std::string>();
    }
    if (auto it = pay_json.find("jti"); it != pay_json.end() && it->is_string()) {
        claims.jti = it->get<std::string>();
    }

    claims.has_exp = extract_int64_claim(pay_json, "exp", claims.exp);
    claims.has_iat = extract_int64_claim(pay_json, "iat", claims.iat);
    claims.has_nbf = extract_int64_claim(pay_json, "nbf", claims.nbf);

    if (extract_int64_claim(pay_json, "per", claims.per)) {
        claims.has_per = true;
    } else if (auto it = pay_json.find("per"); it != pay_json.end() && it->is_boolean()) {
        claims.has_per = true;
        claims.per = it->get<bool>() ? 1 : 0;
    }

    out_claims = std::move(claims);
    if (logger) {
        logger->debug(
            "TokenLifecycle",
            "Inspected JWT claims (iss=" + out_claims.iss +
                ", has_exp=" + std::string(out_claims.has_exp ? "true" : "false") +
                ", has_per=" + std::string(out_claims.has_per ? "true" : "false") + ")");
    }
    return true;
}

bool TokenLifecycle::is_expired(
    const JwtClaims& claims,
    int64_t now_unix,
    int64_t clock_skew_sec) noexcept {
    if (!claims.valid || !claims.has_exp) {
        return true;
    }
    const int64_t skew = std::max<int64_t>(0, clock_skew_sec);
    return (now_unix + skew) >= claims.exp;
}

bool TokenLifecycle::needs_refresh(
    const JwtClaims& claims,
    int64_t now_unix,
    int64_t refresh_window_sec) noexcept {
    if (!claims.valid || !claims.has_exp) {
        return true;
    }
    const int64_t window = std::max<int64_t>(0, refresh_window_sec);
    return (now_unix + window) >= claims.exp;
}

int64_t TokenLifecycle::seconds_remaining(const JwtClaims& claims, int64_t now_unix) noexcept {
    if (!claims.valid || !claims.has_exp) {
        return 0;
    }
    return std::max<int64_t>(0, claims.exp - now_unix);
}

bool TokenLifecycle::is_revoked_or_invalid_grant(
    core::EResult eresult,
    std::string_view detail_code) noexcept {
    if (core::eresult_invalidates_credentials(eresult) ||
        eresult == core::EResult::CachedCredentialInvalid) {
        return true;
    }
    if (!detail_code.empty()) {
        const std::string lower = core::ascii_tolower(detail_code);
        if (lower.find("invalid_grant") != std::string::npos ||
            lower.find("revoked") != std::string::npos ||
            lower.find("token_expired") != std::string::npos ||
            lower.find("credentials_rejected") != std::string::npos) {
            return true;
        }
    }
    return false;
}

ManagedTokenState::~ManagedTokenState() {
    clear();
}

bool ManagedTokenState::set_refresh_token(std::string_view token, const core::Logger* logger) {
    JwtClaims claims;
    if (!TokenLifecycle::inspect_jwt(token, claims, logger)) {
        return false;
    }
    refresh_token_.assign(token);
    refresh_claims_ = std::move(claims);
    revoked_ = false;
    return true;
}

bool ManagedTokenState::set_access_token(std::string_view token, const core::Logger* logger) {
    JwtClaims claims;
    if (!TokenLifecycle::inspect_jwt(token, claims, logger)) {
        return false;
    }
    access_token_.assign(token);
    access_claims_ = std::move(claims);
    return true;
}

void ManagedTokenState::set_account_name(std::string account_name) {
    account_name_ = std::move(account_name);
}

void ManagedTokenState::mark_revoked() noexcept {
    revoked_ = true;
    refresh_token_.clear();
    access_token_.clear();
    refresh_claims_ = JwtClaims{};
    access_claims_ = JwtClaims{};
}

void ManagedTokenState::clear() noexcept {
    account_name_.clear();
    refresh_token_.clear();
    access_token_.clear();
    refresh_claims_ = JwtClaims{};
    access_claims_ = JwtClaims{};
    revoked_ = false;
}

bool ManagedTokenState::refresh_token_expired(int64_t now_unix) const noexcept {
    if (revoked_ || refresh_token_.empty()) {
        return true;
    }
    return TokenLifecycle::is_expired(refresh_claims_, now_unix);
}

bool ManagedTokenState::access_token_needs_refresh(
    int64_t now_unix,
    int64_t refresh_window_sec) const noexcept {
    if (revoked_ || access_token_.empty()) {
        return true;
    }
    return TokenLifecycle::needs_refresh(access_claims_, now_unix, refresh_window_sec);
}

} // namespace readysteam::auth
