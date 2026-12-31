// SPDX-License-Identifier: GPL-3.0-only
#include "Social/EpicSocial.hpp"

#include <iostream>
#include <stdexcept>

namespace {
using namespace ready::epic;

const std::string self(32, '1');
const std::string friendID(32, '2');
const std::string incomingID(32, '3');
const std::string outgoingID(32, '4');
const std::string blockedID(32, '5');
const std::string friendsHost = "https://friends-public-service-prod.ol.epicgames.com";
const std::string accountURL = "https://account-public-service-prod.ol.epicgames.com/account/api/public/account";
const std::string summaryURL = friendsHost + "/friends/api/v1/" + self + "/summary";

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

JSON emptySummary() {
    auto fields = JSON::object();
    for (auto key : {"friends", "incoming", "outgoing", "blocklist"}) fields[key] = JSON::array();
    return fields;
}

JSON accountFixture() {
    return {{"account_id", self}, {"access_token", std::string(32, 'x')}};
}

void checkListAndEmptyResponse() {
    auto list = emptySummary();
    list["friends"].push_back({{"accountId", friendID}, {"alias", "Nickname"}});
    list["incoming"].push_back({{"accountId", incomingID}});
    list["outgoing"].push_back({{"accountId", outgoingID}});
    list["blocklist"].push_back({{"accountId", blockedID}});
    bool empty = false;
    bool presenceReadable = true;
    int lookups = 0;
    Session session(accountFixture(), [&](const HTTPRequest& request) -> HTTPResponse {
        require(request.method == "GET", "friends read used a non-read method");
        if (request.url == summaryURL) return {200, {}, (empty ? emptySummary() : list).dump()};
        if (request.url == "https://presence-public-service-prod.ol.epicgames.com/presence/api/v1/_/" + self + "/presence?circle=friends") {
            if (!presenceReadable) return {403, {}, {}};
            const JSON states = JSON::array({{{"circle", "friends"}, {"presences", JSON::array({
                {{"accountId", friendID}, {"status", "online"}},
                {{"accountId", incomingID}, {"status", "busy"}}
            })}}});
            return {200, {}, states.dump()};
        }
        const auto expected = accountURL + "?accountId=" + friendID + "&accountId=" + incomingID +
            "&accountId=" + outgoingID + "&accountId=" + blockedID;
        require(request.url == expected, "wrong batched account lookup");
        ++lookups;
        const JSON accounts = JSON::array({{{"id", friendID}, {"displayName", "Amico"}}});
        return {200, {}, accounts.dump()};
    });
    auto snapshot = runSocial(session, "social_snapshot", JSON::object()).at("social").at("friends");
    require(snapshot.size() == 4 && lookups == 1, "snapshot or batched lookup incomplete");
    require(snapshot[0].at("displayName") == "Amico" && snapshot[0].at("presence") == "online", "incorrect confirmed name or presence");
    require(snapshot[1].at("presence") == "unknown", "presence of unaccepted friend exposed");
    require(snapshot[1].at("relationship") == "RequestRecipient", "incoming request lost");
    require(snapshot[2].at("relationship") == "RequestInitiator", "outgoing request lost");
    require(snapshot[3].at("relationship") == "Blocked", "blocked account lost");
    presenceReadable = false;
    auto page = runSocial(session, "friends", {{"offset", 0}, {"limit", 2}});
    require(page.at("friends").front().at("presence") == "unknown", "denied presence was interpreted as online or offline");
    page = runSocial(session, "friends", {{"offset", 1}, {"limit", 2}});
    require(page.at("friends").size() == 2 && page.at("total") == 4 && page.at("nextOffset") == 3, "incorrect page");
    empty = true;
    page = runSocial(session, "friends", JSON::object());
    require(page.at("friends").empty() && page.at("nextOffset").is_null() && lookups == 3, "empty list retained old friends");
}

void checkActions() {
    std::string expectedURL;
    std::string expectedMethod;
    unsigned lookups = 0;
    unsigned writes = 0;
    int status = 204;
    Session session(accountFixture(), [&](const HTTPRequest& request) -> HTTPResponse {
        if (request.method == "GET") {
            require(request.url == accountURL + "/displayName/Epic%20Name", "unescaped display name");
            ++lookups;
            const JSON account = {{"id", friendID}};
            return {200, {}, account.dump()};
        }
        require(request.url == expectedURL && request.method == expectedMethod && request.body.empty(), "wrong friend write");
        ++writes;
        return {status, {}, {}};
    });
    expectedURL = friendsHost + "/friends/api/v1/" + self + "/friends/" + friendID;
    expectedMethod = "POST";
    require(runSocial(session, "add_friend", {{"friendID", "Epic Name"}}).at("serverAcknowledged") == true, "request not acknowledged");
    require(runSocial(session, "accept_friend_request", {{"friendID", friendID}}).at("serverAcknowledged") == true, "accept not acknowledged");
    expectedMethod = "DELETE";
    runSocial(session, "decline_friend_request", {{"friendID", friendID}});
    runSocial(session, "remove_friend", {{"friendID", friendID}});
    expectedURL = friendsHost + "/friends/api/v1/" + self + "/blocklist/" + friendID;
    expectedMethod = "POST";
    runSocial(session, "block_friend", {{"friendID", friendID}});
    expectedMethod = "DELETE";
    runSocial(session, "unblock_friend", {{"friendID", friendID}});
    require(writes == 6 && lookups == 1, "wrong number of friend writes");
    status = 403;
    try {
        runSocial(session, "unblock_friend", {{"friendID", friendID}});
        require(false, "denied mutation appeared successful");
    } catch (const Error& error) {
        require(error.code == "permission_denied" && writes == 7, "denied mutation was replayed or returned the wrong error");
    }
    for (const auto& target : {std::string("../friend"), self}) {
        try {
            runSocial(session, "remove_friend", {{"friendID", target}});
            require(false, "bad target was accepted");
        } catch (const Error& error) {
            require(error.code == "invalid_request" && writes == 7, "invalid target reached the service");
        }
    }
}

void checkIncompleteResponse() {
    Session session(accountFixture(), [](const HTTPRequest&) -> HTTPResponse { return {200, {}, R"({"friends":[]})"}; });
    try {
        runSocial(session, "social_snapshot", JSON::object());
        require(false, "incomplete response was interpreted as empty");
    } catch (const Error& error) {
        require(error.code == "invalid_response", "wrong error for incomplete response");
    }
    require(!isSocialOperation("chat_send") && !isSocialOperation("set_presence"), "unsupported social capability exposed");
}

void checkAchievementStates() {
    bool personalReadable = true;
    unsigned reads = 0;
    Session session(accountFixture(), [&](const HTTPRequest& request) -> HTTPResponse {
        require(request.method == "POST" && request.url == "https://epicgames.com/graphql", "wrong achievement service");
        const auto body = JSON::parse(request.body);
        const auto& variables = body.at("variables");
        require(variables.at("sandboxId") == "OfflineSandbox", "incorrect achievement sandbox");
        ++reads;
        if (body.at("query").get<std::string>().find("productAchievementsRecordBySandbox") != std::string::npos) {
            require(variables.at("locale") == "it-IT", "Italian locale was lost");
            return {200, {}, R"({"data":{"Achievement":{"productAchievementsRecordBySandbox":{"totalAchievements":2,
              "achievements":[{"achievement":{"name":"SECRET","hidden":true,"lockedDisplayName":"Spoiler"}},
              {"achievement":{"name":"ONE","unlockedDisplayName":"Primo","lockedDisplayName":"Da fare"}}]}}}})"};
        }
        require(variables.at("epicAccountId") == self, "wrong achievements account");
        if (!personalReadable) return {403, {}, {}};
        return {200, {}, R"({"data":{"PlayerAchievement":{"playerAchievementGameRecordsBySandbox":{"records":[
          {"totalUnlocked":1,"playerAchievements":[{"playerAchievement":{"achievementName":"ONE","unlocked":true,
           "progress":100,"unlockDate":"2026-01-02T03:04:05.001Z"}},
           {"playerAchievement":{"achievementName":"SECRET","unlocked":false,"progress":0}}]}]}}}})"};
    });
    const JSON options = {{"gameID", "OfflineApp"}, {"namespace", "OfflineSandbox"}, {"language", "italian"}};
    auto first = options;
    first["limit"] = 1;
    const auto page = runSocial(session, "achievements", first);
    require(page.at("gameID") == "OfflineApp" && page.at("unlocked") == 1 && page.at("total") == 2 &&
        page.at("hasMore") == true && page.at("personalStateComplete") == true, "incorrect confirmed achievement listing");
    const auto& unlocked = page.at("achievements").front();
    require(unlocked.at("unlocked") == true && unlocked.at("stateKnown") == true, "incorrect unlocked achievement");
    require(unlocked.at("unlockedAt") == 1767323045 && unlocked.at("name") == "Primo", "incorrect achievement name or UTC date");
    auto second = options;
    second["offset"] = 1;
    const auto next = runSocial(session, "achievements", second);
    require(next.at("schemaHash") == page.at("schemaHash") && next.at("hasMore") == false, "unstable achievement pagination");
    const auto& locked = next.at("achievements").front();
    require(locked.at("name") == "Obiettivo nascosto" && locked.at("description") == "", "hidden description was exposed");
    personalReadable = false;
    const auto denied = runSocial(session, "achievements", options);
    require(denied.at("personalStateComplete") == false && denied.at("achievements").front().at("stateKnown") == false &&
        reads == 6, "unknown player progress appeared as confirmed state");
}
}

int main() {
    try {
        checkListAndEmptyResponse();
        checkActions();
        checkIncompleteResponse();
        checkAchievementStates();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
