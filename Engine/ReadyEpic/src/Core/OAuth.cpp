// SPDX-License-Identifier: GPL-3.0-only
#include "OAuth.hpp"

// Protocol and default launcher client reference: Legendary 0.20.43,
// commit f6fb31181594f564e822bcd9f0905aabaf7ad45f,
// legendary/api/egs.py and legendary/api/lgd.py (GPL-3.0).
#include <algorithm>
#include <array>
#include <chrono>
#include <random>
#if defined(__APPLE__)
#include <CommonCrypto/CommonHMAC.h>
#else
#include <openssl/hmac.h>
#endif

namespace ready::epic {
namespace {
constexpr std::string_view oauthHost = "account-public-service-prod03.ol.epicgames.com";
constexpr std::string_view host = "https://account-public-service-prod03.ol.epicgames.com";
constexpr std::string_view tokenPath = "/account/api/oauth/token";
constexpr std::string_view devicePath = "/account/api/oauth/deviceAuthorization";
constexpr std::string_view exchangePath = "/account/api/oauth/exchange";
constexpr std::string_view killSessionPath = "/account/api/oauth/sessions/kill/";
constexpr std::string_view legendaryVersionURL = "https://api.legendary.gl/v1/version.json";

// Public Epic Games Launcher OAuth client identifiers from Legendary 0.20.43
// (legendary/api/egs.py). These identify the launcher client, not a user account.
constexpr std::string_view defaultLauncherClientID = "34a02cf8f4414e29b15921876da36f9a";
constexpr std::string_view defaultLauncherClientSecret = "daafbccc737745039dffe53d94fc76cf";
constexpr std::string_view defaultLauncherVersion = "11.0.1-14907503+++Portal+Release-Live";
constexpr std::string_view defaultStoreUserAgent =
    "EpicGamesLauncher/14.0.8-22004686+++Portal+Release-Live";
constexpr std::string_view defaultLauncherLabel = "Live-EternalKnight";
constexpr std::string_view legendaryUserAgent = "Legendary/0.20.43 (ReadyEpic)";

double epochSeconds() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

const JSON& field(const JSON& object, std::string_view key) {
    static const JSON missing;
    if (object.is_object()) {
        const auto it = object.find(key);
        if (it != object.end()) {
            return *it;
        }
    }
    return missing;
}

bool visible(std::string_view value, std::size_t maximum) {
    return !value.empty() && value.size() <= maximum &&
        std::all_of(value.begin(), value.end(), [](unsigned char ch) { return ch > 32 && ch < 127; });
}

std::string stateTag(const JSON& state) {
    static const auto key = [] {
        std::random_device random;
        std::array<unsigned char, 32> bytes{};
        for (auto& byte : bytes) {
            byte = static_cast<unsigned char>(random());
        }
        return bytes;
    }();
    const auto data = state.dump();
    std::array<unsigned char, 32> digest{};
#if defined(__APPLE__)
    CCHmac(kCCHmacAlgSHA256, key.data(), key.size(), data.data(), data.size(), digest.data());
#else
    unsigned size = 0;
    if (!HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
              reinterpret_cast<const unsigned char*>(data.data()), data.size(), digest.data(), &size) ||
        size != digest.size()) {
        throw Error("internal_error", "Could not protect the Epic authorization state");
    }
#endif
    return base64({reinterpret_cast<const char*>(digest.data()), digest.size()});
}

JSON protectState(JSON state) {
    state["seal"] = stateTag(state);
    return state;
}

bool checkStateTag(JSON state) {
    if (!state.is_object() || state.size() > 8) {
        return false;
    }
    const auto tag = stringField(state, "seal");
    state.erase("seal");
    const auto expected = stateTag(state);
    if (tag.size() != expected.size()) {
        return false;
    }
    unsigned char difference = 0;
    for (std::size_t index = 0; index < tag.size(); ++index) {
        difference |= static_cast<unsigned char>(tag[index] ^ expected[index]);
    }
    return difference == 0;
}

struct ClientCredentials {
    std::string id;
    std::string secret;

    std::string basicHeader() const {
        return "Basic " + base64(id + ":" + secret);
    }
};

struct OAuthClientConfig {
    ClientCredentials launcher;
    ClientCredentials device;
    bool hasDevice = false;
    std::string version;
    std::string label;
    std::string userAgent;
    std::string storeUserAgent;
    std::string source;
};

ClientCredentials parseClientPair(const JSON& object, std::string_view idKey, std::string_view secretKey) {
    if (!object.is_object()) {
        throw Error("oauth_configuration_required", "An authorized Epic OAuth client is unavailable");
    }
    const auto& idValue = field(object, idKey);
    const auto& secretValue = field(object, secretKey);
    if (!idValue.is_string() || !secretValue.is_string()) {
        throw Error("oauth_configuration_required", "An authorized Epic OAuth client is unavailable");
    }
    const auto id = idValue.get<std::string>();
    const auto secret = secretValue.get<std::string>();
    if (!visible(id, 256) || id.find(':') != id.npos || !visible(secret, 4096)) {
        throw Error("oauth_configuration_required", "An authorized Epic OAuth client is unavailable");
    }
    return {id, secret};
}

std::string optionalVisibleField(const JSON& object, std::string_view key, std::size_t maximum,
                                 const std::string& fallback, std::string_view errorCode) {
    if (!object.is_object() || !object.contains(key)) {
        return fallback;
    }
    const auto& value = object.at(key);
    if (!value.is_string()) {
        throw Error(std::string(errorCode), "Invalid Epic OAuth client parameter");
    }
    const auto text = value.get<std::string>();
    if (!visible(text, maximum)) {
        throw Error(std::string(errorCode), "Invalid Epic OAuth client parameter");
    }
    return text;
}

OAuthClientConfig resolveClient(const JSON& configuration) {
    OAuthClientConfig resolved;
    resolved.launcher = {std::string(defaultLauncherClientID), std::string(defaultLauncherClientSecret)};
    resolved.version = std::string(defaultLauncherVersion);
    resolved.label = std::string(defaultLauncherLabel);
    resolved.userAgent = "UELauncher/" + resolved.version + " Windows/10.0.19041.1.256.64bit";
    resolved.storeUserAgent = std::string(defaultStoreUserAgent);
    resolved.source = "legendary_default";

    if (configuration.is_null() || (configuration.is_object() && configuration.empty())) {
        return resolved;
    }
    if (!configuration.is_object()) {
        throw Error("oauth_configuration_required", "An authorized Epic OAuth client is unavailable");
    }

    const bool hasLauncher = configuration.contains("launcher");
    const bool hasNestedEGL = configuration.contains("egl_config");
    const bool hasTopLevelEGL = configuration.contains("client_id") || configuration.contains("client_secret");
    bool versionOverridden = false;

    if (hasLauncher) {
        resolved.launcher = parseClientPair(configuration.at("launcher"), "clientID", "clientSecret");
        resolved.source = "configured";
    } else if (hasNestedEGL) {
        const auto& egl = configuration.at("egl_config");
        resolved.launcher = parseClientPair(egl, "client_id", "client_secret");
        resolved.source = "egl_config";
        if (egl.is_object() && egl.contains("version")) {
            resolved.version = optionalVisibleField(egl, "version", 128, resolved.version,
                                                    "oauth_configuration_required");
            versionOverridden = true;
        }
        resolved.label = optionalVisibleField(egl, "label", 128, resolved.label,
                                              "oauth_configuration_required");
    } else if (hasTopLevelEGL) {
        resolved.launcher = parseClientPair(configuration, "client_id", "client_secret");
        resolved.source = "egl_config";
    }

    if (configuration.contains("version")) {
        resolved.version = optionalVisibleField(configuration, "version", 128, resolved.version,
                                                "oauth_configuration_required");
        versionOverridden = true;
    }
    if (configuration.contains("label")) {
        resolved.label = optionalVisibleField(configuration, "label", 128, resolved.label,
                                              "oauth_configuration_required");
    }
    if (versionOverridden) {
        resolved.userAgent = "UELauncher/" + resolved.version + " Windows/10.0.19041.1.256.64bit";
        resolved.storeUserAgent = "EpicGamesLauncher/" + resolved.version;
    }
    if (configuration.contains("device")) {
        resolved.device = parseClientPair(configuration.at("device"), "clientID", "clientSecret");
        resolved.hasDevice = true;
    }
    return resolved;
}

JSON clientMetadata(const OAuthClientConfig& client) {
    return {
        {"clientID", client.launcher.id},
        {"source", client.source},
        {"deviceFlowConfigured", client.hasDevice},
        {"version", client.version},
        {"label", client.label},
        {"userAgent", client.userAgent},
        {"storeUserAgent", client.storeUserAgent},
        {"oauthHost", std::string(oauthHost)}
    };
}

int seconds(const JSON& result, std::string_view key, int fallback, int minimum, int maximum) {
    const auto& number = field(result, key);
    if (!number.is_number_integer()) {
        return fallback;
    }
    const auto value = number.get<double>();
    return value >= minimum && value <= maximum ? static_cast<int>(value) : fallback;
}

JSON normalized(const JSON& result, const JSON& previous = JSON()) {
    const auto token = stringField(result, "access_token");
    const auto account = stringField(result, "account_id");
    const auto duration = seconds(result, "expires_in", 0, 61, 86400 * 31);
    if (!visible(token, 8192) || account.size() != 32 || duration == 0) {
        throw Error("invalid_response", "Epic did not return a usable account session");
    }
    JSON credentials = previous.is_object() ? previous : JSON::object();
    auto previousAccount = stringField(previous, "account_id");
    if (previousAccount.empty()) {
        previousAccount = stringField(previous, "accountId");
    }
    if (!previousAccount.empty() && account != previousAccount) {
        throw Error("account_changed", "Epic returned a different account during renewal");
    }
    credentials["access_token"] = token;
    credentials["account_id"] = account;
    credentials["expires_in"] = duration;
    credentials["expires_at_epoch"] = epochSeconds() + duration;
    for (const auto key : {"displayName", "display_name", "refresh_token", "token_type", "client_id"}) {
        const auto value = stringField(result, key);
        if (!value.empty() && (std::string_view(key) != "client_id" || visible(value, 256))) {
            credentials[key] = value;
        }
    }
    const auto refresh = seconds(result, "refresh_expires", 0, 1, 86400 * 365);
    if (refresh > 0) {
        credentials["refresh_expires_at_epoch"] = epochSeconds() + refresh;
    }
    return credentials;
}

JSON normalizedClientCredentials(const JSON& result) {
    const auto token = stringField(result, "access_token");
    const auto duration = seconds(result, "expires_in", 0, 61, 86400 * 31);
    if (!visible(token, 8192) || duration == 0) {
        throw Error("invalid_response", "Epic did not return a usable client session");
    }
    JSON credentials = {
        {"access_token", token},
        {"expires_in", duration},
        {"expires_at_epoch", epochSeconds() + duration}
    };
    for (const auto key : {"token_type", "client_id", "expires_at"}) {
        const auto value = stringField(result, key);
        if (!value.empty() && visible(value, 256)) {
            credentials[key] = value;
        }
    }
    const auto& internalClient = field(result, "internal_client");
    if (internalClient.is_boolean()) {
        credentials["internal_client"] = internalClient.get<bool>();
    }
    return credentials;
}

struct OAuth {
    OAuthClientConfig client;
    Transport transport;
    Cancelled cancelled;

    HTTPResponse rawRequest(std::string_view method, const std::string& url, Headers headers,
                            std::string body = {}, std::size_t maxBytes = 65536) const {
        if (cancelled && cancelled()) {
            throw Error("cancelled", "Epic OAuth was cancelled");
        }
        auto response = transport({std::string(method), url, std::move(headers),
                                   std::move(body), maxBytes, cancelled});
        if (cancelled && cancelled()) {
            throw Error("cancelled", "Epic OAuth was cancelled");
        }
        return response;
    }

    HTTPResponse request(std::string_view method, std::string_view path, const std::string& authorization,
                         const Headers& fields = {}) const {
        Headers headers = {{"Authorization", authorization}, {"User-Agent", client.userAgent}};
        std::string body;
        if (!fields.empty() || method == "POST") {
            headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
            body = formEncode(fields);
        }
        return rawRequest(method, std::string(host) + std::string(path), std::move(headers), std::move(body));
    }

    static JSON accepted(const HTTPResponse& response) {
        if (response.status < 200 || response.status >= 300) {
            const auto errorBody = JSON::parse(response.body, nullptr, false);
            const auto errorCode = stringField(errorBody, "errorCode");
            if (errorCode == "errors.com.epicgames.oauth.corrective_action_required") {
                throw Error("corrective_action_required", "Epic requires an account action before signing in",
                            response.status);
            }
            switch (response.status) {
            case 400:
            case 401:
                throw Error("authentication_required", "Epic refused the OAuth grant", response.status);
            case 403:
                throw Error("permission_denied", "Epic denied the OAuth grant", response.status);
            case 429:
                throw Error("rate_limited", "Epic temporarily limited authentication", response.status);
            default:
                throw Error("http_error", "Epic OAuth request failed", response.status);
            }
        }
        const auto result = parseJSON(response.body);
        if (!result.is_object() || result.contains("errorCode")) {
            throw Error("invalid_response", "Epic returned an invalid OAuth response");
        }
        return result;
    }

    JSON launcherGrant(const Headers& fields) const {
        return accepted(request("POST", tokenPath, client.launcher.basicHeader(), fields));
    }

    JSON verifyNew(const JSON& result, const JSON& previous = JSON()) const {
        auto credentials = normalized(result, previous);
        if (!credentials.contains("displayName")) {
            auto display = stringField(credentials, "display_name");
            if (!display.empty()) {
                credentials["displayName"] = std::move(display);
            }
        }
        Session session(credentials, transport, cancelled);
        session.verify();
        return {{"credentials", session.credentials()}, {"clientID", client.launcher.id},
                {"clientSource", client.source}, {"serverAcknowledged", true}};
    }
};

std::string verifiedBrowserURL(std::string_view value) {
    constexpr std::string_view prefix = "https://www.epicgames.com/";
    constexpr std::string_view bare = "https://epicgames.com/";
    if ((!value.starts_with(prefix) && !value.starts_with(bare)) || !visible(value, 2048) ||
        value.find('\\') != value.npos || value.find('#') != value.npos) {
        throw Error("invalid_response", "Epic returned an invalid verification URL");
    }
    return std::string(value);
}

std::string extractCode(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == value.npos || value.size() > 8192) {
        return {};
    }
    value = value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
    if (value.starts_with('{')) {
        const auto data = parseJSON(value);
        value = stringField(data, "authorizationCode");
        if (value.empty()) {
            value = stringField(data, "code");
        }
    } else if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        value = value.substr(1, value.size() - 2);
    } else if (const auto query = value.find('?'); query != value.npos) {
        auto params = std::string_view(value).substr(query + 1);
        while (!params.empty()) {
            const auto next = params.find('&');
            const auto parameter = params.substr(0, next);
            if (parameter.starts_with("code=") || parameter.starts_with("authorizationCode=")) {
                value = std::string(parameter.substr(parameter.find('=') + 1));
                break;
            }
            if (next == params.npos) {
                return {};
            }
            params.remove_prefix(next + 1);
        }
    }
    if (!visible(value, 512) ||
        !std::all_of(value.begin(), value.end(), [](unsigned char ch) {
            return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                ch == '-' || ch == '_';
        })) {
        return {};
    }
    return value;
}

JSON begin(const OAuth& oauth, const JSON& options) {
    const auto profile = stringField(options, "profileID");
    if (!isProfileID(profile)) {
        throw Error("invalid_request", "Select an Epic profile before signing in");
    }
    const auto mode = stringField(options, "mode");
    if (mode == "browser" || (mode == "device" && !oauth.client.hasDevice)) {
        const auto redirect = "https://www.epicgames.com/id/api/redirect?clientId=" +
            urlEncode(oauth.client.launcher.id) + "&responseType=code";
        return {{"url", "https://www.epicgames.com/id/login?redirectUrl=" + urlEncode(redirect)},
                {"clientID", oauth.client.launcher.id},
                {"clientSource", oauth.client.source},
                {"authState", protectState({{"mode", "browser"}, {"profileID", profile},
                 {"clientID", oauth.client.launcher.id},
                 {"expiresAt", static_cast<std::int64_t>(epochSeconds()) + 900}})}, {"expiresIn", 900}};
    }
    if (mode != "device") {
        throw Error("invalid_request", "Choose an Epic browser or device authentication flow");
    }

    const auto deviceBasic = oauth.client.device.basicHeader();
    const auto app = oauth.accepted(oauth.request("POST", tokenPath, deviceBasic,
        {{"grant_type", "client_credentials"}}));
    const auto bearer = stringField(app, "access_token");
    if (!visible(bearer, 8192)) {
        throw Error("invalid_response", "Epic did not return a device client session");
    }
    const auto device = oauth.accepted(oauth.request("POST", devicePath, "Bearer " + bearer,
        {{"prompt", "login"}}));
    const auto challenge = stringField(device, "device_code");
    const auto displayCode = stringField(device, "user_code");
    const int interval = seconds(device, "interval", 10, 5, 120);
    const int duration = seconds(device, "expires_in", 600, 5, 1800);
    if (!visible(challenge, 4096) || !visible(displayCode, 64)) {
        throw Error("invalid_response", "Epic did not return a device challenge");
    }
    auto url = stringField(device, "verification_uri_complete");
    if (url.empty()) {
        auto start = stringField(device, "verification_uri");
        if (start.empty()) {
            start = "https://www.epicgames.com/activate";
        }
        url = start + (start.find('?') == start.npos ? "?userCode=" : "&userCode=") + urlEncode(displayCode);
    }
    return {{"url", verifiedBrowserURL(url)}, {"userCode", displayCode}, {"interval", interval},
            {"expiresIn", duration}, {"clientID", oauth.client.device.id},
            {"authState", protectState({{"mode", "device"}, {"profileID", profile},
             {"clientID", oauth.client.device.id},
             {"deviceCode", challenge}, {"interval", interval},
             {"expiresAt", static_cast<std::int64_t>(epochSeconds()) + duration}})}};
}

const JSON& authState(const JSON& options, std::string_view mode, std::string_view expectedClientID) {
    const auto& state = field(options, "authState");
    const auto& expiry = field(state, "expiresAt");
    const auto profile = stringField(options, "profileID");
    if (!isProfileID(profile) || profile != stringField(state, "profileID") ||
        stringField(state, "mode") != mode || !expiry.is_number() || expiry.get<double>() <= epochSeconds() ||
        !checkStateTag(state) || stringField(state, "clientID") != expectedClientID) {
        throw Error("invalid_auth_state", "Epic authorization expired or belongs to another profile");
    }
    return state;
}

JSON refreshLegendaryConfig(const OAuth& oauth) {
    const auto response = oauth.rawRequest("GET", std::string(legendaryVersionURL),
                                           {{"User-Agent", std::string(legendaryUserAgent)}}, {}, 256 * 1024);
    const auto data = oauth.accepted(response);
    const auto& egl = field(data, "egl_config");
    if (!egl.is_object()) {
        throw Error("invalid_response", "Legendary did not return an Epic client configuration");
    }
    ClientCredentials launcher;
    try {
        launcher = parseClientPair(egl, "client_id", "client_secret");
    } catch (const Error&) {
        throw Error("invalid_response", "Legendary returned an invalid Epic client configuration");
    }
    JSON normalizedConfig = {
        {"launcher", {{"clientID", launcher.id}, {"clientSecret", launcher.secret}}}
    };
    JSON result = {{"clientID", launcher.id}, {"serverAcknowledged", true}};
    if (egl.contains("version")) {
        const auto version = optionalVisibleField(egl, "version", 128, "", "invalid_response");
        normalizedConfig["version"] = version;
        result["version"] = version;
    }
    if (egl.contains("label")) {
        const auto label = optionalVisibleField(egl, "label", 128, "", "invalid_response");
        normalizedConfig["label"] = label;
        result["label"] = label;
    }
    result["configuration"] = std::move(normalizedConfig);
    return result;
}
}

bool isOAuthOperation(std::string_view operation) {
    return operation == "epic_auth_begin" || operation == "epic_auth_poll" ||
        operation == "epic_auth_complete" || operation == "epic_auth_exchange" ||
        operation == "epic_auth_client_credentials" || operation == "epic_auth_invalidate" ||
        operation == "epic_auth_client" || operation == "epic_auth_refresh_config" ||
        operation == "refresh";
}

JSON runOAuth(std::string_view operation, const JSON& configuration, const JSON& credentials,
              const JSON& options, Transport transport, Cancelled cancelled) {
    auto client = resolveClient(configuration);
    if (operation == "epic_auth_client") {
        return clientMetadata(client);
    }
    const OAuth oauth{std::move(client), std::move(transport), std::move(cancelled)};
    if (operation == "epic_auth_refresh_config") {
        return refreshLegendaryConfig(oauth);
    }
    if (operation == "epic_auth_begin") {
        return begin(oauth, options);
    }
    if (operation == "epic_auth_client_credentials") {
        const auto app = oauth.launcherGrant({{"grant_type", "client_credentials"}, {"token_type", "eg1"}});
        return {{"credentials", normalizedClientCredentials(app)}, {"clientID", oauth.client.launcher.id},
                {"clientSource", oauth.client.source}, {"serverAcknowledged", true}};
    }
    if (operation == "epic_auth_exchange") {
        const auto code = extractCode(stringField(options, "exchangeCode"));
        if (code.empty()) {
            throw Error("invalid_request", "Epic exchange code is missing or invalid");
        }
        return oauth.verifyNew(oauth.launcherGrant(
            {{"grant_type", "exchange_code"}, {"exchange_code", code}, {"token_type", "eg1"}}));
    }
    if (operation == "epic_auth_invalidate") {
        const auto token = stringField(credentials, "access_token");
        if (!visible(token, 8192)) {
            throw Error("authentication_required", "Sign in to Epic again");
        }
        const auto response = oauth.request("DELETE", std::string(killSessionPath) + urlEncode(token),
                                            "Bearer " + token);
        if (response.status < 200 || response.status >= 300) {
            (void)OAuth::accepted(response);
        }
        return {{"invalidated", true}, {"serverAcknowledged", true}};
    }
    if (operation == "epic_auth_complete") {
        authState(options, "browser", oauth.client.launcher.id);
        const auto code = extractCode(stringField(options, "code"));
        if (code.empty()) {
            throw Error("invalid_request", "Epic authorization code is missing or invalid");
        }
        return oauth.verifyNew(oauth.launcherGrant(
            {{"grant_type", "authorization_code"}, {"code", code}, {"token_type", "eg1"}}));
    }
    if (operation == "refresh") {
        const auto token = stringField(credentials, "refresh_token");
        if (!visible(token, 8192)) {
            throw Error("authentication_required", "Sign in to Epic again");
        }
        const Session previous(credentials, oauth.transport, oauth.cancelled);
        (void)previous.accountID();
        return oauth.verifyNew(oauth.launcherGrant(
            {{"grant_type", "refresh_token"}, {"refresh_token", token}, {"token_type", "eg1"}}), credentials);
    }
    if (!oauth.client.hasDevice) {
        throw Error("oauth_configuration_required", "An authorized Epic OAuth client is unavailable");
    }
    const auto& state = authState(options, "device", oauth.client.device.id);
    const auto challenge = stringField(state, "deviceCode");
    if (!visible(challenge, 4096)) {
        throw Error("invalid_auth_state", "The Epic device challenge is invalid");
    }
    const auto response = oauth.request("POST", tokenPath, oauth.client.device.basicHeader(),
        {{"grant_type", "device_code"}, {"device_code", challenge}});
    if (response.status == 400 || response.status == 429) {
        const auto body = JSON::parse(response.body, nullptr, false);
        const auto code = stringField(body, "errorCode");
        const auto base = seconds(options, "interval", seconds(state, "interval", 10, 5, 120), 5, 120);
        if (code.ends_with(".authorization_pending") || code == "authorization_pending") {
            return {{"pending", true}, {"interval", base}};
        }
        if (code.ends_with(".slow_down") || code == "slow_down") {
            return {{"pending", true}, {"interval", std::min(base + 5, 120)}};
        }
        if (code.ends_with(".expired_token") || code == "expired_token") {
            throw Error("auth_expired", "The Epic device challenge expired");
        }
    }
    const auto device = oauth.accepted(response);
    const auto account = stringField(device, "account_id");
    const auto access = stringField(device, "access_token");
    if (account.size() != 32 || !visible(access, 8192)) {
        throw Error("invalid_response", "Epic returned an invalid device account");
    }
    const auto exchange = oauth.accepted(oauth.request("GET", exchangePath, "Bearer " + access));
    const auto code = extractCode(stringField(exchange, "code"));
    if (code.empty()) {
        throw Error("invalid_response", "Epic returned an invalid device exchange code");
    }
    return oauth.verifyNew(oauth.launcherGrant(
        {{"grant_type", "exchange_code"}, {"exchange_code", code}, {"token_type", "eg1"}}),
        {{"account_id", account}});
}
}
