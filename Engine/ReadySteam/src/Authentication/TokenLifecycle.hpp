// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Crypto.hpp"
#include "Core/ErrorMapping.hpp"
#include "Core/Logging.hpp"

#include <cstdint>
#include <ctime>
#include <string>
#include <string_view>
#include <vector>

namespace readysteam::auth {

struct JwtClaims {
    bool valid{false};
    std::string sub;
    uint64_t steam_id{0};
    std::string iss;
    std::string jti;
    bool has_per{false};
    int64_t per{0};
    bool has_exp{false};
    int64_t exp{0};
    bool has_iat{false};
    int64_t iat{0};
    bool has_nbf{false};
    int64_t nbf{0};
};

class TokenLifecycle final {
public:
    static constexpr int64_t kDefaultClockSkewSec = 30;
    static constexpr int64_t kDefaultRefreshWindowSec = 300;

    static bool base64url_decode(std::string_view input, std::vector<uint8_t>& out);

    // Parses JWT header and payload claims without ever logging the raw token.
    // Returns true if token has 3 well-formed base64url segments and valid JSON claims.
    static bool inspect_jwt(
        std::string_view token,
        JwtClaims& out_claims,
        const core::Logger* logger = nullptr);

    static bool is_expired(
        const JwtClaims& claims,
        int64_t now_unix = static_cast<int64_t>(std::time(nullptr)),
        int64_t clock_skew_sec = kDefaultClockSkewSec) noexcept;

    static bool needs_refresh(
        const JwtClaims& claims,
        int64_t now_unix = static_cast<int64_t>(std::time(nullptr)),
        int64_t refresh_window_sec = kDefaultRefreshWindowSec) noexcept;

    static int64_t seconds_remaining(
        const JwtClaims& claims,
        int64_t now_unix = static_cast<int64_t>(std::time(nullptr))) noexcept;

    static bool is_revoked_or_invalid_grant(
        core::EResult eresult,
        std::string_view detail_code = {}) noexcept;
};

class ManagedTokenState final {
public:
    ManagedTokenState() = default;
    ~ManagedTokenState();

    ManagedTokenState(const ManagedTokenState&) = delete;
    ManagedTokenState& operator=(const ManagedTokenState&) = delete;
    ManagedTokenState(ManagedTokenState&&) noexcept = default;
    ManagedTokenState& operator=(ManagedTokenState&&) noexcept = default;

    bool set_refresh_token(std::string_view token, const core::Logger* logger = nullptr);
    bool set_access_token(std::string_view token, const core::Logger* logger = nullptr);
    void set_account_name(std::string account_name);

    void mark_revoked() noexcept;
    void clear() noexcept;

    bool has_refresh_token() const noexcept { return !refresh_token_.empty() && !revoked_; }
    bool has_access_token() const noexcept { return !access_token_.empty() && !revoked_; }
    bool is_revoked() const noexcept { return revoked_; }

    const std::string& account_name() const noexcept { return account_name_; }
    const core::SecretBuffer& refresh_token() const noexcept { return refresh_token_; }
    const core::SecretBuffer& access_token() const noexcept { return access_token_; }
    const JwtClaims& refresh_claims() const noexcept { return refresh_claims_; }
    const JwtClaims& access_claims() const noexcept { return access_claims_; }

    bool refresh_token_expired(int64_t now_unix = static_cast<int64_t>(std::time(nullptr))) const noexcept;
    bool access_token_needs_refresh(
        int64_t now_unix = static_cast<int64_t>(std::time(nullptr)),
        int64_t refresh_window_sec = TokenLifecycle::kDefaultRefreshWindowSec) const noexcept;

private:
    std::string account_name_;
    core::SecretBuffer refresh_token_;
    core::SecretBuffer access_token_;
    JwtClaims refresh_claims_;
    JwtClaims access_claims_;
    bool revoked_{false};
};

} // namespace readysteam::auth
