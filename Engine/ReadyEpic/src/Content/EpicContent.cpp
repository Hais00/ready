// SPDX-License-Identifier: GPL-3.0-only
#include "EpicContent.hpp"
#include "EpicPayload.hpp"

#include <algorithm>
#include <map>

namespace ready::epic {
namespace {

constexpr auto assetLimit = 20000;
constexpr auto installationLimit = 4096;

std::string field(const JSON& record, std::string_view name, std::size_t limit = 256) {
    if (!record.is_object()) return {};
    const auto value = record.find(std::string(name));
    if (value == record.end() || !value->is_string()) return {};
    const auto& text = value->get_ref<const std::string&>();
    if (text.empty() || text.size() > limit || std::any_of(text.begin(), text.end(), [](unsigned char ch) {
            return ch < 0x20 || ch == 0x7f;
        })) return {};
    return text;
}

void checkPlatform(std::string_view platform) {
    if (platform != "Windows" && platform != "Mac")
        throw Error("invalid_platform", "Choose Windows or Mac for Epic assets");
}

bool eligible(std::string_view app, std::string_view nameSpace, std::string_view item) {
    return !app.empty() && app != "1" && !nameSpace.empty() && nameSpace != "ue" && !item.empty();
}

} // namespace

JSON fetchAssets(Session& session, std::string_view platform) {
    checkPlatform(platform);
    // Same Live asset index as StoreBridge/bridge.py and pinned Legendary 0.20.43.
    auto assets = session.authenticatedJSON(
        "GET", "https://launcher-public-service-prod06.ol.epicgames.com/launcher/api/public/assets/"
            + std::string(platform) + "?label=Live");
    if (!assets.is_array() || assets.size() > assetLimit)
        throw Error("invalid_asset_response", "Epic returned an invalid content asset index");
    return assets;
}

JSON contentVersions(const JSON& assets, const JSON& installations, std::string_view platform) {
    checkPlatform(platform);
    if (!assets.is_array() || assets.size() > assetLimit)
        throw Error("invalid_asset_response", "Epic returned an invalid content asset index");
    if (!installations.is_array() || installations.size() > installationLimit)
        throw Error("invalid_request", "Too many or invalid Epic installation records");

    std::map<std::string, const JSON*> live;
    for (const auto& asset : assets) {
        const auto app = field(asset, "appName");
        if (app.empty()) continue;
        const auto [it, inserted] = live.emplace(app, &asset);
        if (!inserted && it->second && *it->second != asset) it->second = nullptr;
    }
    std::map<std::string, const JSON*> installed;
    for (const auto& installation : installations) {
        const auto app = field(installation, "appName");
        if (app.empty()) continue;
        const auto [it, inserted] = installed.emplace(app, &installation);
        if (!inserted && it->second && *it->second != installation) it->second = nullptr;
    }

    auto projected = JSON::array();
    auto updates = JSON::array();
    for (const auto& [app, asset] : live) {
        if (!asset) continue;
        const auto assetPlatform = field(*asset, "platform");
        if (asset->contains("platform") && assetPlatform != platform) continue;
        const auto nameSpace = field(*asset, "namespace");
        const auto item = field(*asset, "catalogItemId");
        const auto version = field(*asset, "buildVersion", 1024);
        if (!eligible(app, nameSpace, item) || version.empty()) continue;
        const auto manifest = field(*asset, "manifestId");
        JSON build = {{"appName", app}, {"platform", platform}, {"namespace", nameSpace},
                      {"catalogItemId", item}, {"buildVersion", version}};
        if (!manifest.empty()) build["manifestID"] = manifest;

        const auto previous = installed.find(app);
        if (!installations.empty() && (previous == installed.end() || !previous->second)) continue;
        if (previous != installed.end() && previous->second) {
            const auto& entry = *previous->second;
            if (field(entry, "namespace") != nameSpace || field(entry, "catalogItemId") != item) continue;
            const auto oldVersion = field(entry, "buildVersion", 1024);
            const auto oldManifest = field(entry, "manifestID");
            // Publisher builds are opaque labels. A change targets the current Live
            // build, including publisher rollbacks; a missing baseline proves nothing.
            if (!oldVersion.empty() &&
                (oldVersion != version || (!oldManifest.empty() && !manifest.empty() && oldManifest != manifest)))
                updates.push_back(build);
        }
        projected.push_back(std::move(build));
    }
    return {{"assets", std::move(projected)}, {"updates", std::move(updates)}};
}

bool isContentOperation(std::string_view operation) noexcept {
    return operation == "epic_content_versions" || isPayloadOperation(operation);
}

JSON runContent(Session& session, std::string_view operation, const JSON& options) {
    if (!isContentOperation(operation)) throw Error("unsupported_operation", "Unknown Epic content operation");
    if (isPayloadOperation(operation)) return runPayload(session, operation, options);
    const auto platform = field(options, "platform");
    checkPlatform(platform);
    const auto expected = field(options, "accountID");
    if (expected.empty() || session.accountID() != expected)
        throw Error("credentials_changed", "Epic account changed before checking content");
    const auto installations = options.value("installations", JSON::array());
    if (!installations.is_array() || installations.size() > installationLimit)
        throw Error("invalid_request", "Too many or invalid Epic installation records");
    auto result = contentVersions(fetchAssets(session, platform), installations, platform);
    if (session.accountID() != expected)
        throw Error("credentials_changed", "Epic account changed while checking content");
    result["type"] = "result";
    result["accountID"] = expected;
    result["platform"] = platform;
    return result;
}

} // namespace ready::epic
