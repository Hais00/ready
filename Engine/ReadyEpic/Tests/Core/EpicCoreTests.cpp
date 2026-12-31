// SPDX-License-Identifier: GPL-3.0-only
#include "Cloud/CloudFiles.hpp"
#include "Cloud/SaveFormat.hpp"
#include "Content/BuildPatch.hpp"
#include "Core/Dispatch.hpp"
#include <ReadyEpic/ReadyEpic.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>

using namespace ready::epic;

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "ReadyEpic test failed: " << message << '\n';
        std::exit(1);
    }
}

template<class Test>
void expectError(std::string_view code, Test run) {
    try {
        run();
    } catch (const Error& error) {
        require(error.code == code, "unexpected error classification");
        return;
    }
    require(false, "expected operation to fail");
}

const std::string account(32, 'a');
const std::string anotherAccount(32, 'b');
const std::string fixtureAuthorization(32, 'z');

JSON fixtureCredentials() {
    return {{"account_id", account}, {"access_token", fixtureAuthorization}};
}

HTTPResponse response(JSON value, int status = 200) {
    return {status, {}, value.dump()};
}

JSON verification(const std::string& id = account) {
    return {{"account_id", id}, {"expires_in", 1800}, {"display_name", "Example Player"}};
}

JSON fixtureAsset() {
    return {{"appName", "example"}, {"namespace", "sample"}, {"catalogItemId", "catalog"},
            {"buildVersion", "build+3"}, {"assetId", "ExampleAsset"}, {"labelName", "Live"},
            {"unknownProperty", "server-internal"}};
}

void sessionErrors() {
    int calls = 0;
    Session session(fixtureCredentials(), [&](const HTTPRequest& request) {
        ++calls;
        require(request.headers.back().first == "Authorization", "bearer header was omitted");
        require(request.headers.back().second.substr(7) == fixtureAuthorization, "invalid bearer header");
        return response(verification());
    });
    require(session.verify().at("displayName") == "Example Player", "verified display name");
    require(session.verify().at("accountID") == account && calls == 1, "verify caches one request identity");
    expectError("invalid_endpoint", [&] { session.authenticatedJSON("GET", "https://epicgames.com@local.invalid/"); });
    expectError("invalid_endpoint", [&] { session.authenticatedJSON("GET", "http://epicgames.com/"); });
    expectError("invalid_endpoint", [&] { session.authenticatedJSON("GET", "https://epicgames.com:443/"); });
    expectError("invalid_request", [&] {
        session.authenticatedJSON("GET", "https://epicgames.com/", {{"auTHorization", "injected"}});
    });
    require(calls == 1, "unsafe inputs were passed to the transport");

    for (const auto& [status, code] : {
        std::pair{302, "http_error"}, {401, "authentication_required"}, {403, "permission_denied"},
        {429, "rate_limited"}, {500, "http_error"}
    }) {
        Session rejected(fixtureCredentials(), [&](const HTTPRequest&) {
            return response({}, status);
        });
        expectError(code, [&] { rejected.verify(); });
    }

    auto expired = fixtureCredentials();
    expired["expires_at_epoch"] = 1;
    Session stale(expired, [&](const HTTPRequest&) {
        require(false, "expired keychain data reached the network");
        return response({});
    });
    expectError("authentication_required", [&] { stale.verify(); });

    Session wrong(fixtureCredentials(), [&](const HTTPRequest&) {
        return response(verification(anotherAccount));
    });
    expectError("account_changed", [&] { wrong.verify(); });

    Session oversized(fixtureCredentials(), [&](const HTTPRequest&) {
        return HTTPResponse{200, {}, "too long"};
    });
    expectError("response_too_large", [&] {
        oversized.authenticatedHTTP({"GET", "https://epicgames.com/", {}, {}, 1});
    });
    require(urlEncode("a/&é") == "a%2F%26%C3%A9", "opaque Epic path segments");
}

void nativeLibrary() {
    bool pageTwo = false;
    bool sawmac = false;
    const auto output = dispatch("library", fixtureCredentials(), JSON::object(), [&](const HTTPRequest& request) {
        if (request.url.ends_with("/oauth/verify")) {
            return response(verification());
        }
        if (request.url.ends_with("includeMetadata=true")) {
            return response({{"records", JSON::array({fixtureAsset()})},
                             {"responseMetadata", {{"nextCursor", "x/y+z"}}}});
        }
        if (request.url.ends_with("&cursor=x%2Fy%2Bz")) {
            pageTwo = true;
            return response({{"records", JSON::array()}});
        }
        if (request.url.ends_with("/assets/Windows?label=Live")) {
            return response(JSON::array({fixtureAsset()}));
        }
        if (request.url.ends_with("/assets/Mac?label=Live")) {
            sawmac = true;
            return response(JSON::array());
        }
        require(request.url.find("/sample/bulk/items?id=catalog&") != std::string::npos, "correct catalog identity");
        return response({{"catalog", {{"title", "Example Game"},
            {"customAttributes", {{"OwnershipToken", {{"value", "TRUE"}}}}}}}});
    });
    require(pageTwo && sawmac, "library pagination and platform requests");
    require(output.at("type") == "result", "standard store result");
    const auto& games = output.at("games");
    require(games.size() == 1 && games[0].at("title") == "Example Game", "projected library title");
    const auto& game = games[0];
    require(game.at("variants").size() == 1 && game.at("variants")[0].at("platform") == "windows",
            "only actual asset variants");
    require(game.at("metadata").at("requiresOwnershipToken") == true, "publisher token flag");
    require(!game.at("metadata").at("asset").contains("unknownProperty"), "only safe asset fields exported");

    int pageCount = 0;
    expectError("pagination_loop", [&] {
        dispatch("library", fixtureCredentials(), JSON::object(), [&](const HTTPRequest& request) {
            if (request.url.ends_with("/oauth/verify")) {
                return response(verification());
            }
            ++pageCount;
            return response({{"records", JSON::array()}, {"responseMetadata", {{"nextCursor", "repeat"}}}});
        });
    });
    require(pageCount == 2, "stops repeated library cursor");
}

void launchAuthorization() {
    JSON options = {{"gameID", "example"}, {"expectedAccount", account}, {"platform", "windows"},
                    {"metadata", {{"namespace", "sample"}, {"catalogItemId", "catalog"}}},
                    {"additionalArguments", JSON::array({"-test-argument"})},
                    {"installationRequiresOwnershipToken", true}};
    const auto exchangeValue = std::string(32, 'k');
    int requests = 0;
    const auto transport = [&](const HTTPRequest& request) {
        ++requests;
        if (request.url.ends_with("/oauth/verify")) {
            return response(verification());
        }
        if (request.url.ends_with("/assets/Windows?label=Live")) {
            return response(JSON::array({fixtureAsset()}));
        }
        if (request.url.find("/sample/bulk/items") != request.url.npos) {
            return response({{"catalog", {{"title", "Example Game"}}}});
        }
        if (request.url.ends_with("/ownershipToken")) {
            require(request.method == "POST", "publisher ownership operation");
            require(request.body == "nsCatalogItemId=sample%3Acatalog", "binds ownership to selected title");
            return HTTPResponse{200, {}, std::string(2, '\x01')};
        }
        require(request.url.ends_with("/oauth/exchange"), "correct launch exchange");
        return response({{"code", exchangeValue}});
    };
    const auto output = dispatch("launch_info", fixtureCredentials(), options, transport);
    require(requests == 5 && output.at("ownershipToken") == "AQE=", "installed ownership requirement honored");
    require(output.at("arguments")[0] == "-test-argument", "existing publisher arguments preserved");
    require(output.at("arguments")[2] == "-AUTH_PASSWORD=" + exchangeValue, "server exchange passed privately");
    require(output.at("sensitiveArguments") == true, "launch response marked sensitive");

    requests = 0;
    options["expectedAccount"] = anotherAccount;
    expectError("cloud_account_changed", [&] { dispatch("launch_info", fixtureCredentials(), options, transport); });
    require(requests == 0, "account changes veto requests");
    options["expectedAccount"] = account;
    options["metadata"]["catalogItemId"] = "different";
    expectError("not_entitled", [&] { dispatch("launch_info", fixtureCredentials(), options, transport); });
    require(requests == 2, "mismatched asset never mints launch credentials");

    requests = 0;
    options["metadata"]["catalogItemId"] = "catalog";
    options["launchMethod"] = "epicDesktop";
    const auto desktop = dispatch("launch_info", fixtureCredentials(), options, transport);
    require(desktop.at("launchURI") ==
            "com.epicgames.launcher://apps/sample%3Acatalog%3Aexample?action=launch",
            "desktop launch refers to the verified edition");
    require(requests == 2 && !desktop.contains("arguments") && !desktop.contains("ownershipToken"),
            "desktop launcher owns all credential issuance");

    requests = 0;
    options["platform"] = "macOS";
    expectError("invalid_launch_metadata", [&] { dispatch("launch_info", fixtureCredentials(), options, transport); });
    require(requests == 0, "desktop protocol requires a Windows edition");
}

void oauthGrants() {
    const JSON configuration = {{"launcher", {{"clientID", std::string(32, 't')},
                                              {"clientSecret", std::string(32, 's')}}}};
    const std::string profile = "11111111-2222-3333-4444-555555555555";
    const auto result = dispatch("epic_auth_begin", nullptr, {{"mode", "browser"}, {"profileID", profile}},
       [](const HTTPRequest&) {
         require(false, "browser preparation stays offline");
         return response({});
       }, configuration);
    require(stringField(result, "url").starts_with("https://www.epicgames.com/id/login?redirectUrl="),
            "official Legendary browser authorization URL");
    const auto code = std::string(32, 'n');
    int requests = 0;
    const auto fakeTransport = [&](const HTTPRequest& request) {
        ++requests;
        if (request.url.ends_with("/oauth/token")) {
            require(request.body.find("grant_type=authorization_code") != request.body.npos ||
                    request.body.find("grant_type=refresh_token") != request.body.npos, "verified grant type");
            require(request.headers[0].second.starts_with("Basic "), "configuration used privately");
            return response({{"account_id", account}, {"access_token", fixtureAuthorization}, {"expires_in", 1800}});
        }
        require(request.url.ends_with("/oauth/verify"), "new session verified before credentials returned");
        return response(verification());
    };
    JSON input = {{"authState", result.at("authState")}, {"profileID", "11111111-2222-3333-4444-555555555556"}, {"code", code}};
    expectError("invalid_auth_state", [&] {
        dispatch("epic_auth_complete", nullptr, input, fakeTransport, configuration);
    });
    require(requests == 0, "another profile cannot use a pending authorization");
    input["profileID"] = profile;
    input["authState"]["expiresAt"] = result.at("authState").at("expiresAt").get<double>() + 60;
    expectError("invalid_auth_state", [&] {
        dispatch("epic_auth_complete", nullptr, input, fakeTransport, configuration);
    });
    require(requests == 0, "a modified pending authorization is rejected before the grant");
    input["authState"] = result.at("authState");
    const auto saved = dispatch("epic_auth_complete", nullptr, input, fakeTransport, configuration);
    require(requests == 2 && saved.at("serverAcknowledged") == true, "native browser code grant");
    require(saved.at("credentials").at("account_id") == account, "native browser profile identity");
    auto previous = saved.at("credentials");
    previous["refresh_token"] = std::string(64, 'r');
    const auto renewed = dispatch("refresh", previous, JSON::object(), fakeTransport, configuration);
    require(requests == 4 && renewed.at("credentials").at("account_id") == account, "native refresh keeps account");
    expectError("cancelled", [&] {
        dispatch("refresh", previous, JSON::object(), fakeTransport, configuration, [] { return true; });
    });
    require(requests == 4, "cancelled OAuth never reaches the service");
}

void oauthDeviceChallenge() {
    const JSON app = {{"clientID", std::string(32, 't')}, {"clientSecret", std::string(32, 's')}};
    const JSON configuration = {{"launcher", app}, {"device", app}};
    const std::string profile = "11111111-2222-3333-4444-555555555555";
    int grants = 0;
    int exchanges = 0;
    const auto transport = [&](const HTTPRequest& request) {
        if (request.url.ends_with("/oauth/deviceAuthorization")) {
            return response({{"device_code", std::string(32, 'y')}, {"user_code", "EXAMPLE"},
                {"verification_uri", "https://www.epicgames.com/activate"}, {"interval", 5}, {"expires_in", 600}});
        }
        if (request.url.ends_with("/oauth/exchange")) {
            ++exchanges;
            return response({{"code", std::string(32, 'k')}});
        }
        if (request.url.ends_with("/oauth/verify")) {
            return response(verification());
        }
        require(request.url.ends_with("/oauth/token"), "device grants use the Epic account endpoint");
        if (request.body.starts_with("grant_type=device_code")) {
            ++grants;
            if (grants == 1) {
                return response({{"errorCode", "errors.com.epicgames.oauth.authorization_pending"}}, 400);
            }
            if (grants == 2) {
                return response({{"errorCode", "errors.com.epicgames.oauth.slow_down"}}, 429);
            }
        }
        return response({{"account_id", account}, {"access_token", fixtureAuthorization}, {"expires_in", 1800}});
    };
    const auto start = dispatch("epic_auth_begin", nullptr, {{"mode", "device"}, {"profileID", profile}},
        transport, configuration);
    require(start.at("url") == "https://www.epicgames.com/activate?userCode=EXAMPLE", "device verifier URL");
    const JSON options = {{"authState", start.at("authState")}, {"profileID", profile}};
    const auto pending = dispatch("epic_auth_poll", nullptr, options, transport, configuration);
    require(pending.at("pending") == true && pending.at("interval") == 5, "device authorization pending");
    const auto limited = dispatch("epic_auth_poll", nullptr, options, transport, configuration);
    require(limited.at("pending") == true && limited.at("interval") == 10, "device polling honors slow down");
    const auto auth = dispatch("epic_auth_poll", nullptr, options, transport, configuration);
    require(exchanges == 1 && auth.at("credentials").at("account_id") == account, "verified device exchange");
    const auto browser = dispatch("epic_auth_begin", nullptr, {{"mode", "device"}, {"profileID", profile}},
        [](const HTTPRequest&) {
            require(false, "browser fallback requires no network");
            return response({});
        }, JSON{{"launcher", app}});
    require(browser.at("authState").at("mode") == "browser", "launcher-only provisioning supports browser flow");
}

void oauthLegendaryClient() {
    constexpr std::string_view legendaryID = "34a02cf8f4414e29b15921876da36f9a";
    constexpr std::string_view legendarySecret = "daafbccc737745039dffe53d94fc76cf";
    const std::string expectedBasic = "Basic " + base64(std::string(legendaryID) + ":" + std::string(legendarySecret));
    const std::string profile = "11111111-2222-3333-4444-555555555555";

    // Null/empty configuration resolves to the built-in Legendary 0.20.43 launcher client.
    const auto info = dispatch("epic_auth_client", nullptr, JSON::object(),
        [](const HTTPRequest&) {
            require(false, "client inspection stays offline");
            return response({});
        });
    require(info.at("clientID") == legendaryID && info.at("source") == "legendary_default" &&
            info.at("deviceFlowConfigured") == false &&
            stringField(info, "userAgent").starts_with("UELauncher/11.0.1-14907503+++Portal+Release-Live "),
            "default Legendary client metadata");
    require(!info.contains("clientSecret"), "client metadata never exposes secret");

    // Empty config still starts the Legendary browser login flow (including device fallback).
    const auto begin = dispatch("epic_auth_begin", nullptr, {{"mode", "device"}, {"profileID", profile}},
        [](const HTTPRequest&) {
            require(false, "browser begin stays offline");
            return response({});
        }, JSON::object());
    require(begin.at("clientID") == legendaryID && begin.at("clientSource") == "legendary_default" &&
            begin.at("authState").at("mode") == "browser" &&
            stringField(begin, "url").find(legendaryID) != std::string::npos,
            "default Legendary browser login URL");

    // Mismatched override client cannot complete an authState minted for the default client.
    const JSON altConfig = {{"launcher", {{"clientID", std::string(32, 'x')},
                                          {"clientSecret", std::string(32, 'y')}}}};
    expectError("invalid_auth_state", [&] {
        dispatch("epic_auth_complete", nullptr,
                 {{"authState", begin.at("authState")}, {"profileID", profile}, {"code", std::string(32, 'c')}},
                 [](const HTTPRequest&) {
                     require(false, "client mismatch must not reach token endpoint");
                     return response({});
                 }, altConfig);
    });

    // Quoted authorization code works with default Legendary client credentials.
    int calls = 0;
    const auto completed = dispatch("epic_auth_complete", nullptr,
        {{"authState", begin.at("authState")}, {"profileID", profile},
         {"code", "\"" + std::string(32, 'q') + "\""}},
        [&](const HTTPRequest& request) {
            ++calls;
            if (request.url.ends_with("/oauth/token")) {
                require(request.headers[0].second == expectedBasic, "default Legendary Basic auth header");
                require(request.headers[1].first == "User-Agent" &&
                        request.headers[1].second.starts_with("UELauncher/"), "Legendary User-Agent header");
                require(request.body.find("grant_type=authorization_code") != request.body.npos &&
                        request.body.find("code=" + std::string(32, 'q')) != request.body.npos,
                        "quoted auth code stripped cleanly");
                return response({{"account_id", account}, {"access_token", fixtureAuthorization},
                                 {"expires_in", 7200}, {"client_id", legendaryID}, {"token_type", "bearer"}});
            }
            require(request.url.ends_with("/oauth/verify"), "verify after default client login");
            return response(verification());
        });
    require(calls == 2 && completed.at("clientID") == legendaryID &&
            completed.at("clientSource") == "legendary_default" &&
            completed.at("credentials").at("client_id") == legendaryID,
            "default Legendary authorization_code flow");

    // client_credentials grant (app token, no account_id).
    const auto appToken = dispatch("epic_auth_client_credentials", nullptr, JSON::object(),
        [&](const HTTPRequest& request) {
            require(request.method == "POST" && request.url.ends_with("/oauth/token"), "token endpoint");
            require(request.headers[0].second == expectedBasic, "Basic auth on client_credentials");
            require(request.body == "grant_type=client_credentials&token_type=eg1", "client_credentials body");
            return response({{"access_token", fixtureAuthorization}, {"expires_in", 14400},
                             {"token_type", "bearer"}, {"client_id", legendaryID}, {"internal_client", true}});
        });
    require(appToken.at("credentials").at("access_token") == fixtureAuthorization &&
            appToken.at("credentials").at("internal_client") == true &&
            !appToken.at("credentials").contains("account_id"),
            "client_credentials token normalization");

    // exchange_code grant + session invalidation.
    const auto exchanged = dispatch("epic_auth_exchange", nullptr,
        {{"exchangeCode", std::string(32, 'e')}},
        [&](const HTTPRequest& request) {
            if (request.url.ends_with("/oauth/token")) {
                require(request.headers[0].second == expectedBasic, "Basic auth on exchange_code");
                require(request.body.find("grant_type=exchange_code") != request.body.npos &&
                        request.body.find("exchange_code=" + std::string(32, 'e')) != request.body.npos,
                        "exchange_code body");
                return response({{"account_id", account}, {"access_token", fixtureAuthorization}, {"expires_in", 3600}});
            }
            return response(verification());
        });
    require(exchanged.at("credentials").at("account_id") == account && exchanged.at("serverAcknowledged") == true,
            "exchange_code flow verified");

    const auto killed = dispatch("epic_auth_invalidate", exchanged.at("credentials"), JSON::object(),
        [&](const HTTPRequest& request) {
            require(request.method == "DELETE" &&
                    request.url.ends_with("/oauth/sessions/kill/" + fixtureAuthorization), "session kill URL");
            require(request.headers[0].second == "Bearer " + fixtureAuthorization, "session kill bearer");
            return HTTPResponse{204, {}, {}};
        });
    require(killed.at("invalidated") == true && killed.at("serverAcknowledged") == true,
            "session kill accepts 204");

    // corrective_action_required error classification.
    expectError("corrective_action_required", [&] {
        dispatch("epic_auth_client_credentials", nullptr, JSON::object(), [&](const HTTPRequest&) {
            return response({{"errorCode", "errors.com.epicgames.oauth.corrective_action_required"}}, 400);
        });
    });

    // Legendary egl_config schema override (nested and top-level) and refresh config.
    const auto refreshed = dispatch("epic_auth_refresh_config", nullptr, JSON::object(),
        [&](const HTTPRequest& request) {
            require(request.method == "GET" && request.url == "https://api.legendary.gl/v1/version.json",
                    "Legendary version endpoint");
            return response({{"egl_config", {
                {"client_id", "override-id"}, {"client_secret", "override-secret"},
                {"version", "15.18.2-29993784+++Portal+Release-Live"},
                {"label", "Live-HighlandWarrior"}
            }}});
        });
    require(refreshed.at("configuration").at("launcher").at("clientID") == "override-id" &&
            refreshed.at("version") == "15.18.2-29993784+++Portal+Release-Live",
            "Legendary version config parsed");

    const auto eglInfo = dispatch("epic_auth_client", nullptr, JSON::object(),
        [](const HTTPRequest&) { return response({}); },
        {{"egl_config", {{"client_id", "nested-id"}, {"client_secret", "nested-secret"},
                         {"version", "15.18.2-test"}, {"label", "Live-Test"}}}});
    require(eglInfo.at("clientID") == "nested-id" && eglInfo.at("source") == "egl_config" &&
            eglInfo.at("userAgent") == "UELauncher/15.18.2-test Windows/10.0.19041.1.256.64bit" &&
            eglInfo.at("storeUserAgent") == "EpicGamesLauncher/15.18.2-test" &&
            eglInfo.at("label") == "Live-Test",
            "nested egl_config override applied");

    const auto topLevelInfo = dispatch("epic_auth_client", nullptr, JSON::object(),
        [](const HTTPRequest&) { return response({}); },
        {{"client_id", "top-id"}, {"client_secret", "top-secret"}});
    require(topLevelInfo.at("clientID") == "top-id" && topLevelInfo.at("source") == "egl_config",
            "top-level egl_config override applied");

    // Malformed explicit overrides fail closed instead of falling back silently.
    for (const JSON& bad : {
        JSON{{"launcher", {{"clientID", "bad:id"}, {"clientSecret", "secret"}}}},
        JSON{{"launcher", {{"clientID", "only-id"}}}},
        JSON{{"client_id", "only-id"}},
        JSON{{"egl_config", nullptr}},
        JSON{{"version", "bad version with space"}},
        JSON{{"device", {{"clientID", "bad"}}}},
    }) {
        expectError("oauth_configuration_required", [&] {
            dispatch("epic_auth_client", nullptr, JSON::object(),
                     [](const HTTPRequest&) { return response({}); }, bad);
        });
    }

    // C ABI works without oauth_configuration (falls back to Legendary default client).
    const std::string opts = R"({"mode":"browser","profileID":"11111111-2222-3333-4444-555555555555"})";
    uint8_t* raw = nullptr;
    std::size_t rawSize = 0;
    const auto status = ready_epic_execute("epic_auth_begin", nullptr, 0,
        reinterpret_cast<const uint8_t*>(opts.data()), opts.size(), &raw, &rawSize);
    require(status == 0 && raw != nullptr && rawSize != 0, "C ABI default Legendary begin succeeded");
    const auto parsed = JSON::parse(raw, raw + rawSize);
    ready_epic_free(raw, rawSize);
    require(parsed.at("type") == "result" && parsed.at("clientID") == legendaryID &&
            parsed.at("clientSource") == "legendary_default",
            "C ABI uses default Legendary client");
}

void cloudRoundTrip() {
    using namespace ready::epic::content;
    using namespace ready::epic::cloud;
    Folder scratch(fs::canonical(fs::temp_directory_path()));
    const auto root = scratch.path() / "play";
    const auto state = scratch.path() / "data";
    fs::create_directory(root);
    fs::create_directory(state);
    fs::permissions(state, fs::perms::owner_all);
    fs::create_directory(root / "test");
    const auto localFile = root / "test/player.sav";
    const auto excluded = root / "settings.conf";
    const std::string prior = "local save";
    const std::string cloudData = "offline remote save";
    writeNewFile(localFile, prior);
    writeNewFile(excluded, "keep");

    Manifest build;
    build.feature = 18;
    build.appName = "example" + account;
    build.buildVersion = "2001.02.03-04.05.06";
    build.custom["CloudSaveFolder"] = "Example";
    const Guid guid{1, 2, 3, 4};
    auto& chunk = build.chunks[guid];
    chunk.guid = guid;
    const auto chunkData = writeChunk(cloudData, chunk);
    build.files.push_back({"test\\player.sav", "", sha1(cloudData), {}, {},
                           {{guid, 0, static_cast<std::uint32_t>(cloudData.size())}}, cloudData.size()});
    const auto manifestData = writeManifest(build);
    expectError("invalid_buildpatch", [&] { parseManifest(manifestData); });
    const auto decoded = parseManifest(manifestData, true);
    require(decoded.custom == build.custom && decoded.files.size() == 1, "Legendary manifest wire format round trip");
    require(parseChunk(chunkData, decoded.chunks.at(guid)).starts_with(cloudData), "Legendary chunk wire format round trip");

    const auto remoteKey = "fixture/" + account + "/example/";
    auto manifestName = "manifests/" + build.buildVersion + ".manifest";
    const auto chunkName = chunk.path(18);
    std::map<std::string, std::string> bytes = {{manifestName, manifestData}, {chunkName, chunkData}};
    int writes = 0;
    int manifestWrites = 0;
    int listings = 0;
    int overwriteLocalAtListing = 0;
    int changeRemoteAfterChunks = 0;
    const std::string signedURL = "https://fixture.invalid/";
    const auto transport = [&](const HTTPRequest& request) -> HTTPResponse {
        if (request.url.ends_with("/oauth/verify")) {
            return response(verification());
        }
        if (request.url.ends_with("/assets/Windows?label=Live")) {
            return response(JSON::array({fixtureAsset()}));
        }
        if (request.url.find("/sample/bulk/items") != request.url.npos) {
            return response({{"catalog", {{"customAttributes", {
                {"CloudSaveFolder", {{"value", "Example"}}},
                {"CloudIncludeList", {{"value", "*.sav"}}}
            }}}}});
        }
        if (request.url.starts_with(signedURL)) {
            require(request.headers.empty(), "signed save URLs never receive account authorization");
            const auto leaf = request.url.substr(signedURL.size());
            if (request.method == "PUT") {
                bytes[leaf] = request.body;
                ++writes;
                if (changeRemoteAfterChunks && !leaf.starts_with("manifests/")) {
                    manifestName = "manifests/2001.02.03-04.05.07.manifest";
                    auto changed = build;
                    changed.buildVersion = "2001.02.03-04.05.07";
                    bytes[manifestName] = writeManifest(changed);
                    changeRemoteAfterChunks = 0;
                }
                if (leaf.starts_with("manifests/")) {
                    require(writes > 1, "save chunks uploaded before manifest");
                    manifestName = leaf;
                    ++manifestWrites;
                }
                return {200, {}, {}};
            }
            return {200, {}, bytes.at(leaf)};
        }
        require(request.url.find("/egstore/savesync/" + account + "/example/") != request.url.npos,
                "cloud service is scoped to the authorized title");
        JSON files = JSON::object();
        if (request.method == "POST") {
            const auto body = parseJSON(request.body);
            for (const auto& entry : body.at("files")) {
                const auto name = entry.get<std::string>();
                files[remoteKey + name] = {{"readLink", signedURL + name}, {"writeLink", signedURL + name}};
            }
        } else {
            ++listings;
            if (listings == overwriteLocalAtListing) {
                fs::remove(excluded);
                writeNewFile(excluded, "changed while restoring");
            }
            files[remoteKey + manifestName] = {{"readLink", signedURL + manifestName}};
        }
        return response({{"files", files}});
    };
    JSON options = {{"account", account}, {"profileID", "11111111-2222-3333-4444-555555555555"},
                    {"gameID", "example"}, {"platform", "windows"}, {"directory", root.string()},
                    {"stateRoot", state.string()}};
    auto snapshot = dispatch("epic_cloud_check", fixtureCredentials(), options, transport).at("cloud");
    require(snapshot.at("status") == "ready" && snapshot.at("remote") != snapshot.at("local"),
            "checks Epic and local save digests");
    snapshot.erase("status");
    options["action"] = "download";
    options["snapshot"] = snapshot;
    {
        const auto remoteLock = privateFolders(state, {"Backups", "EpicCloud", ".AccountLocks", account, "example"});
        Lock held(remoteLock);
        expectError("cloud_busy", [&] {
            auto alternate = options;
            alternate["profileID"] = "11111111-2222-3333-4444-555555555556";
            dispatch("epic_cloud_apply", fixtureCredentials(), alternate, transport);
        });
    }
    overwriteLocalAtListing = listings + 2;
    expectError("cloud_version_changed", [&] {
        dispatch("epic_cloud_apply", fixtureCredentials(), options, transport);
    });
    require(readStableFile(root, "test/player.sav", 1024) == prior, "intervening local changes prevent restore");
    require(readStableFile(root, "settings.conf", 1024) == "changed while restoring",
            "competing excluded save data remains intact");
    const auto apply = dispatch("epic_cloud_apply", fixtureCredentials(), options, transport).at("cloud");
    require(apply.at("digest") == snapshot.at("remote"), "cloud restoration reports verified digest");
    require(readStableFile(root, "test/player.sav", 1024) == cloudData &&
            readStableFile(root, "settings.conf", 1024) == "changed while restoring",
            "atomic cloud restoration preserves exclusions");

    fs::remove(localFile);
    writeNewFile(localFile, "new local revision");
    expectError("cloud_version_changed", [&] {
        dispatch("epic_cloud_apply", fixtureCredentials(), options, transport);
    });
    snapshot = dispatch("epic_cloud_check", fixtureCredentials(), options, transport).at("cloud");
    snapshot.erase("status");
    options["action"] = "upload";
    options["snapshot"] = snapshot;
    changeRemoteAfterChunks = 1;
    expectError("cloud_version_changed", [&] {
        dispatch("epic_cloud_apply", fixtureCredentials(), options, transport);
    });
    require(manifestWrites == 0, "an intervening remote revision prevents publishing");
    snapshot = dispatch("epic_cloud_check", fixtureCredentials(), options, transport).at("cloud");
    snapshot.erase("status");
    options["snapshot"] = snapshot;
    const auto upload = dispatch("epic_cloud_apply", fixtureCredentials(), options, transport).at("cloud");
    require(manifestWrites == 1 && upload.at("digest") == snapshot.at("local"),
            "Epic cloud upload requires a verified published revision");
    require(readStableFile(root, "test/player.sav", 1024) == "new local revision", "upload keeps local save");
}

void boundary() {
    require(ready_epic_abi_version() == READY_EPIC_ABI_VERSION, "C ABI version");
    const std::string options = "{}";
    uint8_t* result = nullptr;
    std::size_t count = 0;
    const auto status = ready_epic_execute("epic_verify_session", nullptr, 0,
        reinterpret_cast<const uint8_t*>(options.data()), options.size(), &result, &count);
    require(status == 0 && result != nullptr && count != 0, "recoverable C ABI errors use a result");
    const auto object = JSON::parse(result, result + count);
    ready_epic_free(result, count);
    require(object.at("code") == "authentication_required", "unauthenticated requests stay offline");
}
}

int main() {
    sessionErrors();
    nativeLibrary();
    launchAuthorization();
    oauthGrants();
    oauthDeviceChallenge();
    oauthLegendaryClient();
    cloudRoundTrip();
    boundary();
}
