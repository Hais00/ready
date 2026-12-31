// SPDX-License-Identifier: GPL-3.0-only
#include "Store.hpp"

#include "Content/EpicContent.hpp"

#include <algorithm>
#include <map>
#include <set>

namespace ready::epic {
namespace {
constexpr std::string_view libraryURL =
    "https://library-service.live.use1a.on.epicgames.com/library/api/public/items?includeMetadata=true";
constexpr std::string_view entitlementsURL =
    "https://entitlement-public-service-prod08.ol.epicgames.com/entitlement/api/account/";
constexpr std::string_view catalogURL =
    "https://catalog-public-service-prod06.ol.epicgames.com/catalog/api/shared/namespace/";
constexpr std::string_view exchangeURL =
    "https://account-public-service-prod03.ol.epicgames.com/account/api/oauth/exchange";
constexpr std::string_view ownershipURL =
    "https://ecommerceintegration-public-service-ecomprod02.ol.epicgames.com/ecommerceintegration/api/public/platforms/EPIC/identities/";

const JSON& field(const JSON& object, std::string_view key) {
    static const JSON missing;
    if (object.is_object()) {
        const auto found = object.find(key);
        if (found != object.end()) {
            return *found;
        }
    }
    return missing;
}

bool trueField(const JSON& object, std::string_view key) {
    const auto& value = field(object, key);
    return value.is_boolean() && value.get<bool>();
}

bool allowedIdentity(std::string_view identity) {
    return !identity.empty() && identity.size() <= 256 &&
        std::all_of(identity.begin(), identity.end(), [](unsigned char ch) {
            return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.';
        });
}

std::string firstString(const JSON& object, std::initializer_list<std::string_view> keys) {
    for (const auto key : keys) {
        auto value = stringField(object, key);
        if (!value.empty()) {
            return value;
        }
    }
    return {};
}

constexpr std::size_t libraryItemLimit = 20000;
using LibraryItems = std::map<std::string, JSON>;

void checkLibrarySize(const LibraryItems& items) {
    if (items.size() > libraryItemLimit) {
        throw Error("pagination_limit", "Epic library exceeded the item limit");
    }
}

void readLibraryItems(Session& session, LibraryItems& items) {
    std::set<std::string> seen;
    std::string cursor;
    for (int pageIndex = 0; pageIndex < 1000; ++pageIndex) {
        auto url = std::string(libraryURL);
        if (!cursor.empty()) {
            url += "&cursor=" + urlEncode(cursor);
        }
        const auto page = session.authenticatedJSON("GET", url);
        const auto& records = field(page, "records");
        if (!records.is_array()) {
            throw Error("invalid_response", "Epic returned an invalid library page");
        }
        for (const auto& record : records) {
            auto app = firstString(record, {"appName", "appId", "catalogItemId"});
            if (allowedIdentity(app) && app != "1" && stringField(record, "namespace") != "ue" &&
                stringField(record, "sandboxType") != "PRIVATE") {
                items.try_emplace(std::move(app), record);
            }
        }
        checkLibrarySize(items);
        cursor = stringField(field(page, "responseMetadata"), "nextCursor");
        if (cursor.empty()) {
            return;
        }
        if (cursor.size() > 4096 || !seen.insert(cursor).second) {
            throw Error("pagination_loop", "Epic returned an invalid library cursor");
        }
    }
    throw Error("pagination_limit", "Epic library exceeded the pagination limit");
}

void readEntitlements(Session& session, LibraryItems& items) {
    constexpr int pageSize = 1000;
    for (int pageIndex = 0; pageIndex < 100; ++pageIndex) {
        const auto url = std::string(entitlementsURL) + urlEncode(session.accountID()) +
            "/entitlements?start=" + std::to_string(pageIndex * pageSize) +
            "&count=" + std::to_string(pageSize);
        const auto entitlements = session.authenticatedJSON("GET", url);
        if (!entitlements.is_array()) {
            throw Error("invalid_response", "Epic returned invalid entitlements");
        }
        for (const auto& entitlement : entitlements) {
            auto app = firstString(entitlement, {"entitlementName", "catalogItemId"});
            if (allowedIdentity(app) && app != "1" && !stringField(entitlement, "grantDate").empty() &&
                stringField(entitlement, "namespace") != "ue" &&
                field(entitlement, "active") != JSON(false)) {
                items.try_emplace(app, JSON{{"appName", app},
                    {"catalogItemId", stringField(entitlement, "catalogItemId")},
                    {"namespace", stringField(entitlement, "namespace")}});
            }
        }
        checkLibrarySize(items);
        if (entitlements.size() < pageSize) {
            return;
        }
    }
    throw Error("pagination_limit", "Epic entitlements exceeded the pagination limit");
}

JSON catalogItem(Session& session, const std::string& space, const std::string& item) {
    const auto response = session.authenticatedJSON("GET", std::string(catalogURL) +
        urlEncode(space) + "/bulk/items?id=" + urlEncode(item) +
        "&includeDLCDetails=true&includeMainGameDetails=true&country=US&locale=en");
    return field(response, item);
}

JSON platformVariant(std::string_view platform) {
    return {{"id", platform}, {"platform", platform}, {"architecture", "unknown"},
            {"installed", false}, {"arguments", JSON::array()},
            {"verification", "Store metadata only; inspect the installed binary"}};
}

std::string artwork(const JSON& detail, const JSON& record) {
    const std::set<std::string> types = {
        "DieselGameBoxTall", "OfferImageTall", "Thumbnail", "DieselGameBox",
        "OfferImageWide", "CodeRedemption_340x440"
    };
    std::string fallback;
    for (const auto* data : {&detail, &record}) {
        const auto& images = field(*data, "keyImages");
        if (!images.is_array()) {
            continue;
        }
        for (const auto& image : images) {
            auto url = stringField(image, "url");
            if (!url.starts_with("https://")) {
                continue;
            }
            if (types.contains(stringField(image, "type"))) {
                return url;
            }
            if (fallback.empty()) {
                fallback = std::move(url);
            }
        }
    }
    return fallback;
}

bool requiresOwnershipToken(const JSON& detail) {
    const auto& attribute = field(field(field(detail, "customAttributes"), "OwnershipToken"), "value");
    if (attribute.is_boolean()) {
        return attribute.get<bool>();
    }
    if (!attribute.is_string()) {
        return false;
    }
    auto value = attribute.get<std::string>();
    for (char& ch : value) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch + ('a' - 'A'));
        }
    }
    return value == "true";
}

struct Assets {
    JSON asset;
    JSON variants = JSON::array();
};

std::map<std::string, Assets> groupAssets(Session& session, LibraryItems& records) {
    std::map<std::string, Assets> assets;
    for (const auto& [remote, local] : {std::pair{"Windows", "windows"}, {"Mac", "macOS"}}) {
        for (const auto& asset : fetchAssets(session, remote)) {
            const auto app = stringField(asset, "appName");
            const auto space = stringField(asset, "namespace");
            const auto item = stringField(asset, "catalogItemId");
            if (!allowedIdentity(app) || app == "1" || !allowedIdentity(space) || space == "ue" ||
                !allowedIdentity(item)) {
                continue;
            }
            const auto it = records.try_emplace(app, asset).first;
            const auto knownSpace = stringField(it->second, "namespace");
            const auto knownItem = stringField(it->second, "catalogItemId");
            if ((!knownSpace.empty() && knownSpace != space) || (!knownItem.empty() && knownItem != item)) {
                continue;
            }
            auto& group = assets[app];
            if (group.asset.is_null()) {
                group.asset = asset;
            }
            const auto alreadyAdded = std::any_of(group.variants.begin(), group.variants.end(),
                [&](const JSON& variant) { return stringField(variant, "platform") == local; });
            if (!alreadyAdded) {
                group.variants.push_back(platformVariant(local));
            }
        }
        checkLibrarySize(records);
    }
    return assets;
}

JSON gameMetadata(const std::string& app, const std::string& space, const std::string& item,
                  const JSON& asset, const JSON& detail) {
    const auto& mainGame = field(detail, "mainGameItem");
    const auto mainGameID = stringField(mainGame, "id");
    const auto& sourceCategories = field(detail, "categories");
    JSON categories = JSON::array();
    bool isDLC = !mainGameID.empty();
    bool isTool = false;
    if (sourceCategories.is_array()) {
        for (const auto& category : sourceCategories) {
            const auto path = stringField(category, "path");
            if (path.empty()) {
                continue;
            }
            categories.push_back(path);
            isDLC |= path == "addons";
            isTool |= path == "projects" || path == "asset-format/game-engine" ||
                path == "type/format-item" || path == "mods";
        }
    }
    JSON assetMetadata = JSON::object();
    for (const auto key : {"appName", "assetId", "buildVersion", "catalogItemId", "labelName", "namespace"}) {
        const auto value = stringField(asset, key);
        if (!value.empty()) {
            assetMetadata[key] = value;
        }
    }
    JSON metadata = {
        {"namespace", space}, {"catalogItemId", item}, {"appName", app},
        {"asset", std::move(assetMetadata)},
        {"libraryKind", isDLC ? "dlc" : isTool ? "tool" : "game"},
        {"isDLC", isDLC}, {"categories", categories}
    };
    metadata["requiresOwnershipToken"] = requiresOwnershipToken(detail);
    const auto attributes = field(detail, "customAttributes");
    const auto arguments = stringField(field(attributes, "AdditionalCommandline"), "value");
    if (!arguments.empty()) {
        metadata["additionalCommandLine"] = arguments;
    }
    if (!mainGameID.empty()) {
        metadata["parentCatalogItemId"] = mainGameID;
        metadata["parentTitle"] = stringField(mainGame, "title");
        metadata["parentGameID"] = "epic:" + mainGameID;
    }
    const auto& dlc = field(detail, "dlcItemList");
    if (dlc.is_array()) {
        JSON ids = JSON::array();
        for (const auto& child : dlc) {
            auto id = stringField(child, "id");
            if (!id.empty()) {
                ids.push_back(std::move(id));
            }
        }
        metadata["dlcItemIDs"] = std::move(ids);
    }
    return metadata;
}

JSON authorizedAsset(Session& session, const JSON& options, std::string_view platform) {
    const auto app = stringField(options, "gameID");
    const auto& metadata = field(options, "metadata");
    const auto expectedSpace = stringField(metadata, "namespace");
    const auto expectedItem = stringField(metadata, "catalogItemId");
    JSON match;
    for (const auto& asset : fetchAssets(session, platform)) {
        const auto space = stringField(asset, "namespace");
        const auto item = stringField(asset, "catalogItemId");
        if (stringField(asset, "appName") != app || !allowedIdentity(space) || space == "ue" ||
            !allowedIdentity(item) || (!expectedSpace.empty() && expectedSpace != space) ||
            (!expectedItem.empty() && expectedItem != item)) {
            continue;
        }
        if (match.is_object() &&
            (stringField(match, "namespace") != space || stringField(match, "catalogItemId") != item)) {
            throw Error("not_entitled", "Epic returned conflicting identities for the selected edition");
        }
        match = asset;
    }
    if (!match.is_object()) {
        throw Error("not_entitled", "The Epic account has no asset for the selected edition");
    }
    return match;
}
}

JSON library(Session& session) {
    const auto identity = session.verify();
    LibraryItems records;
    bool libraryAvailable = true;
    try {
        readLibraryItems(session, records);
    } catch (const Error& error) {
        if ((error.status != 403 && error.status != 404) || !records.empty()) {
            throw;
        }
        libraryAvailable = false;
    }
    if (records.empty()) {
        try {
            readEntitlements(session, records);
        } catch (const Error& error) {
            if (!libraryAvailable || (error.status != 403 && error.status != 404) || !records.empty()) {
                throw;
            }
        }
    }
    auto assets = groupAssets(session, records);
    std::map<std::pair<std::string, std::string>, JSON> details;
    JSON games = JSON::array();
    for (const auto& [app, record] : records) {
        const auto assetIt = assets.find(app);
        const Assets empty;
        const auto& found = assetIt == assets.end() ? empty : assetIt->second;
        auto space = stringField(record, "namespace");
        auto item = stringField(record, "catalogItemId");
        if (space.empty()) {
            space = stringField(found.asset, "namespace");
        }
        if (item.empty()) {
            item = stringField(found.asset, "catalogItemId");
        }
        JSON detail;
        if (allowedIdentity(space) && allowedIdentity(item)) {
            auto [cached, inserted] = details.try_emplace({space, item});
            if (inserted) {
                try {
                    cached->second = catalogItem(session, space, item);
                } catch (const Error& error) {
                    if (error.status != 404) {
                        throw;
                    }
                }
            }
            detail = cached->second;
        }
        auto title = stringField(detail, "title");
        if (title.empty()) {
            title = stringField(record, "title");
        }
        const auto art = artwork(detail, record);
        games.push_back({
            {"id", "epic:" + app}, {"store", "epic"}, {"storeID", app},
            {"title", title.empty() ? app : title}, {"artworkURL", art.empty() ? JSON() : JSON(art)},
            {"variants", found.variants}, {"selectedVariant", nullptr}, {"engine", "automatic"},
            {"saveRules", JSON::array()}, {"metadata", gameMetadata(app, space, item, found.asset, detail)}
        });
    }
    return {{"games", std::move(games)}, {"accountID", stringField(identity, "accountID")}};
}

JSON launchInfo(Session& session, const JSON& options) {
    const auto account = session.accountID();
    const auto expected = stringField(options, "expectedAccount");
    if (options.contains("expectedAccount") && expected != account) {
        throw Error("cloud_account_changed", "Epic account changed before launch");
    }
    const auto app = stringField(options, "gameID");
    const auto platform = stringField(options, "platform");
    if (!allowedIdentity(app) || app == "1" ||
        (platform != "windows" && platform != "macOS")) {
        throw Error("invalid_launch_metadata", "The selected Epic title or edition is invalid");
    }
    const auto method = stringField(options, "launchMethod");
    const bool desktop = method == "epicDesktop";
    if (options.contains("launchMethod") && method != "direct" &&
        (!desktop || platform != "windows")) {
        throw Error("invalid_launch_metadata", "Unsupported Epic launch method");
    }
    const auto& extra = field(options, "additionalArguments");
    if (!extra.is_null() && (!extra.is_array() || extra.size() > 256)) {
        throw Error("invalid_launch_metadata", "Invalid publisher launch arguments");
    }
    JSON arguments = JSON::array();
    for (const auto& value : extra) {
        if (!value.is_string()) {
            throw Error("invalid_launch_metadata", "Invalid publisher launch arguments");
        }
        const auto& arg = value.get_ref<const std::string&>();
        if (arg.size() > 4096 || arg.find('\0') != arg.npos) {
            throw Error("invalid_launch_metadata", "Invalid publisher launch arguments");
        }
        arguments.push_back(value);
    }
    auto locale = stringField(options, "locale");
    if (locale.empty()) {
        locale = "en";
    }
    if (!allowedIdentity(locale) || locale.size() > 35) {
        throw Error("invalid_launch_metadata", "Invalid Epic launch locale");
    }
    const auto identity = session.verify();
    const auto asset = authorizedAsset(session, options, platform == "windows" ? "Windows" : "Mac");
    const auto space = stringField(asset, "namespace");
    const auto item = stringField(asset, "catalogItemId");
    if (desktop) {
        // The registered Epic Games Launcher handles prerequisites, login
        // and the title bootstrapper when it receives the URI.
        return {{"launchMethod", "epicDesktop"},
                {"launchURI", "com.epicgames.launcher://apps/" + urlEncode(space + ":" + item + ":" + app)
                                + "?action=launch"}};
    }
    const auto detail = catalogItem(session, space, item);
    if (!detail.is_object()) {
        throw Error("missing_launch_metadata", "Epic did not return publisher launch requirements");
    }
    const bool ownershipRequired = requiresOwnershipToken(detail) ||
        trueField(field(options, "metadata"), "requiresOwnershipToken") ||
        trueField(options, "installationRequiresOwnershipToken");
    JSON token;
    if (ownershipRequired) {
        const auto response = session.authenticatedHTTP({
            "POST", std::string(ownershipURL) + urlEncode(account) + "/ownershipToken",
            {{"Content-Type", "application/x-www-form-urlencoded"}},
            "nsCatalogItemId=" + urlEncode(space + ":" + item), 65536
        });
        if (response.body.empty()) {
            throw Error("invalid_response", "Epic returned no ownership token");
        }
        token = base64(response.body);
    }
    const auto exchange = session.authenticatedJSON("GET", std::string(exchangeURL));
    const auto code = stringField(exchange, "code");
    if (!allowedIdentity(code)) {
        throw Error("invalid_response", "Epic returned an invalid launch exchange code");
    }

    for (const auto& arg : std::vector<std::string>{
        "-AUTH_LOGIN=unused", "-AUTH_PASSWORD=" + code, "-AUTH_TYPE=exchangecode",
        "-epicapp=" + app, "-epicenv=Prod", "-EpicPortal", "-epicuserid=" + account,
        "-epiclocale=" + locale
    }) {
        arguments.push_back(arg);
    }
    const auto display = stringField(identity, "displayName");
    if (!display.empty() && display.size() <= 256 && display.find('\0') == display.npos) {
        arguments.push_back("-epicusername=" + display);
    }
    arguments.push_back("-epicsandboxid=" + space);
    return {{"arguments", std::move(arguments)}, {"environment", JSON::object()},
            {"sensitiveArguments", true}, {"ownershipToken", std::move(token)}};
}
}
