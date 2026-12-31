// SPDX-License-Identifier: GPL-3.0-only
#include "../../src/Content/EpicContent.hpp"
#include "EpicPayloadFixtures.hpp"

#include <iostream>

using namespace ready::epic;

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--dump-legacy-fixture") {
        std::cout << test::legacyManifestFixture().dump() << '\n';
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--inspect-legacy-fixture") {
        std::cout << test::legacyProjection().dump() << '\n';
        return 0;
    }
    const JSON windows = {
        {"appName", "OfflineExample"}, {"platform", "Windows"}, {"namespace", "test"},
        {"catalogItemId", "a"}, {"buildVersion", "1.9-publisher-rebuild"}, {"manifestId", "new"}
    };
    JSON old = windows;
    old.erase("platform");
    old.erase("manifestId");
    old["buildVersion"] = "2.0";
    if (contentVersions(JSON::array({windows}), JSON::array({old}), "Windows")["updates"].size() != 1)
        return 1; // Publisher rollback still changes the Live build.
    if (!contentVersions(JSON::array({windows}), JSON::array({old}), "Mac")["updates"].empty())
        return 2;
    old["namespace"] = "other";
    if (!contentVersions(JSON::array({windows}), JSON::array({old}), "Windows")["updates"].empty())
        return 3;
    old["namespace"] = "test";
    old["buildVersion"] = windows["buildVersion"];
    if (!contentVersions(JSON::array({windows}), JSON::array({old}), "Windows")["updates"].empty())
        return 4;
    old["manifestID"] = "old";
    if (contentVersions(JSON::array({windows}), JSON::array({old}), "Windows")["updates"].size() != 1)
        return 5;
    JSON duplicate = windows;
    duplicate["catalogItemId"] = "different";
    if (!contentVersions(JSON::array({windows, duplicate}), JSON::array({old}), "Windows")["updates"].empty())
        return 6;
    if (contentVersions(JSON::array({windows, windows}), JSON::array({old}), "Windows")["updates"].size() != 1)
        return 7;
    old.erase("buildVersion");
    if (!contentVersions(JSON::array({windows}), JSON::array({old}), "Windows")["updates"].empty())
        return 8;
    try {
        contentVersions(JSON::object(), JSON::array(), "Windows");
        return 9;
    } catch (const Error& e) {
        if (e.code != "invalid_asset_response") return 10;
    }
    try { test::exercisePayload(); }
    catch (const std::exception& error) {
        std::cerr << "Epic payload fixture failed: " << error.what() << '\n';
        return 11;
    }
    std::cout << "Epic content policy and payload fixtures passed\n";
}
