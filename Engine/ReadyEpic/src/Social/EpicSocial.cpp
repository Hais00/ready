// SPDX-License-Identifier: GPL-3.0-only
#include "Social/EpicSocial.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <map>

namespace ready::epic {
namespace {
// StoreBridge/epic_adapter.py at e0489ccb52846c9a2bec4f9bde3b65562d180e82 describes the
// classic endpoints. The V1 friends and presence routes also match the public
// interoperability reference LeleDerGrasshalmi/FortniteEndpointsDocumentation
// at fd9976b18b9eae22993f168bef47cf6a0998a07e (FriendsService and PresenceService).
constexpr auto friendsService = "https://friends-public-service-prod.ol.epicgames.com";
constexpr auto accountService = "https://account-public-service-prod.ol.epicgames.com/account/api/public/account";
constexpr auto presenceService = "https://presence-public-service-prod.ol.epicgames.com/presence/api/v1/_/";
constexpr auto graphQL = "https://epicgames.com/graphql";
constexpr std::size_t maximumRelationships = 10000;
constexpr std::array relationships{
    std::pair{"friends", "Friend"}, std::pair{"incoming", "RequestRecipient"},
    std::pair{"outgoing", "RequestInitiator"}, std::pair{"blocklist", "Blocked"}
};

struct FriendAction {
    std::string_view name;
    const char* method;
    const char* resource;
};
constexpr std::array actions{
    FriendAction{"add_friend", "POST", "friends"},
    FriendAction{"accept_friend_request", "POST", "friends"},
    FriendAction{"remove_friend", "DELETE", "friends"},
    FriendAction{"decline_friend_request", "DELETE", "friends"},
    FriendAction{"block_friend", "POST", "blocklist"},
    FriendAction{"unblock_friend", "DELETE", "blocklist"}
};

std::string member(const JSON& value, const char* name) {
    if (!value.is_object()) return {};
    const auto item = value.find(name);
    if (item == value.end() || !item->is_string()) return {};
    return item->get<std::string>();
}

std::string normalizedID(std::string id) {
    if (id.size() != 32 || id.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) return {};
    for (char& byte : id) {
        if (byte >= 'A' && byte <= 'F') byte += 'a' - 'A';
    }
    return id;
}

std::string resolveTarget(Session& session, const JSON& options, std::string_view operation) {
    auto target = member(options, "friendID");
    if (target.empty()) target = member(options, "targetID");
    if (target.empty()) target = member(options, "steamID");
    if (const auto id = normalizedID(target); !id.empty()) return id;
    if (operation != "add_friend" || target.empty() || target.size() > 256 ||
        std::ranges::any_of(target, [](unsigned char ch) { return ch <= 0x20 && ch != ' '; }) ||
        target.find_first_of("/\\\x7f") != std::string::npos || target == "." || target == "..") {
        throw Error("invalid_request", "Indica un nome Epic Games o un ID account valido.");
    }
    const auto account = session.authenticatedJSON("GET", std::string(accountService) + "/displayName/" + urlEncode(target));
    auto id = normalizedID(member(account, "id"));
    if (id.empty()) throw Error("invalid_response", "Epic Games non ha restituito un account valido.");
    return id;
}

struct Relationship {
    const char* kind;
    std::string alias;
    std::string name;
    std::string presence = "unknown";
};

const JSON& property(const JSON& value, const char* name) {
    static const JSON missing;
    if (!value.is_object()) return missing;
    const auto item = value.find(name);
    return item != value.end() ? *item : missing;
}

void readPresence(Session& session, const std::string& account, std::map<std::string, Relationship>& people) {
    if (!std::ranges::any_of(people, [](const auto& entry) { return std::string_view(entry.second.kind) == "Friend"; })) return;
    JSON circles;
    try {
        circles = session.authenticatedJSON("GET", std::string(presenceService) + account + "/presence?circle=friends");
    } catch (const Error& error) {
        if (error.code == "cancelled") throw;
        return;
    }
    if (!circles.is_array()) return;
    constexpr std::array<std::string_view, 7> states{"online", "away", "busy", "offline", "snooze", "lookingtotrade", "lookingtoplay"};
    for (const auto& circle : circles) {
        const auto& presences = property(circle, "presences");
        if (member(circle, "circle") != "friends" || !presences.is_array() || presences.size() > maximumRelationships) continue;
        for (const auto& row : presences) {
            const auto found = people.find(normalizedID(member(row, "accountId")));
            if (found == people.end() || std::string_view(found->second.kind) != "Friend") continue;
            auto status = member(row, "status");
            if (std::ranges::find(states, status) != states.end()) found->second.presence = std::move(status);
        }
    }
}

JSON friendList(Session& session, const std::string& account) {
    const auto summary = session.authenticatedJSON("GET", std::string(friendsService) + "/friends/api/v1/" + account + "/summary");
    if (!summary.is_object()) throw Error("invalid_response", "L’elenco amici Epic Games non è valido.");
    std::map<std::string, Relationship> people;
    std::size_t entries = 0;
    for (const auto& [key, kind] : relationships) {
        const auto group = summary.find(key);
        if (group == summary.end() || !group->is_array() || group->size() > maximumRelationships - entries) {
            throw Error("invalid_response", "L’elenco amici Epic Games è incompleto o troppo grande.");
        }
        entries += group->size();
        for (const auto& row : *group) {
            auto id = normalizedID(row.is_string() ? row.get<std::string>() : member(row, "accountId"));
            if (id.empty() || id == account) throw Error("invalid_response", "L’elenco amici Epic Games contiene un account non valido.");
            people.insert_or_assign(std::move(id), Relationship{kind, member(row, "alias"), member(row, "displayName")});
        }
    }

    auto next = people.begin();
    while (next != people.end()) {
        std::string url = std::string(accountService) + '?';
        for (unsigned count = 0; count < 50 && next != people.end(); ++count, ++next) {
            if (count != 0) url += '&';
            url += "accountId=" + next->first;
        }
        try {
            const auto response = session.authenticatedJSON("GET", url);
            if (!response.is_array()) continue;
            for (const auto& row : response) {
                auto found = people.find(normalizedID(member(row, "id")));
                auto name = member(row, "displayName");
                if (found != people.end() && !name.empty()) found->second.name = std::move(name);
            }
        } catch (const Error& error) {
            if (error.code == "cancelled") throw;
            // Names are enrichment. Keep the confirmed list with its aliases and IDs.
            break;
        }
    }

    readPresence(session, account, people);
    JSON result = JSON::array();
    for (const auto& [id, friendInfo] : people) {
        const auto& label = !friendInfo.name.empty() ? friendInfo.name : !friendInfo.alias.empty() ? friendInfo.alias : id;
        result.push_back({{"id", id}, {"displayName", label}, {"presence", friendInfo.presence}, {"relationship", friendInfo.kind}});
    }
    return result;
}

std::size_t paginationValue(const JSON& options, const char* key, std::size_t fallback, std::size_t minimum) {
    if (!options.is_object() || !options.contains(key)) return fallback;
    const auto& value = options.at(key);
    if (!value.is_number_integer() || value < minimum || value > maximumRelationships) {
        throw Error("invalid_request", "Paginazione dell’elenco amici Epic Games non valida.");
    }
    return value.get<std::size_t>();
}

JSON query(Session& session, const char* graph, JSON variables) {
    const JSON body = {{"query", graph}, {"variables", std::move(variables)}};
    const auto result = session.authenticatedJSON("POST", graphQL, {{"Content-Type", "application/json"}}, body.dump());
    const auto& errors = property(result, "errors");
    if (!errors.is_null() && (!errors.is_array() || !errors.empty())) {
        throw Error("achievement_schema_unavailable", "Epic Games non ha restituito gli obiettivi richiesti.");
    }
    return property(result, "data");
}

JSON unlockDate(std::string_view value) {
    using namespace std::chrono;
    if (value.size() < 20 || value.back() != 'Z' || value[4] != '-' || value[7] != '-' ||
        value[10] != 'T' || value[13] != ':' || value[16] != ':' ||
        (value.size() > 20 && (value[19] != '.' || value.size() == 21))) return nullptr;
    const auto digits = [](std::string_view text) {
        return !text.empty() && text.find_first_not_of("0123456789") == text.npos;
    };
    if (value.size() > 20 && !digits(value.substr(20, value.size() - 21))) return nullptr;
    const auto number = [value, digits](std::size_t start, std::size_t count) {
        const auto text = value.substr(start, count);
        return digits(text) ? std::stoi(std::string(text)) : -1;
    };
    const auto yr = number(0, 4), mo = number(5, 2), dy = number(8, 2);
    const auto hr = number(11, 2), mn = number(14, 2), sc = number(17, 2);
    const auto day = year(yr) / month(static_cast<unsigned>(mo)) / std::chrono::day(static_cast<unsigned>(dy));
    if (yr < 1970 || !day.ok() || hr < 0 || hr > 23 || mn < 0 || mn > 59 || sc < 0 || sc > 59) return nullptr;
    const auto epoch = duration_cast<seconds>((sys_days(day) + hours(hr) + minutes(mn) + seconds(sc)).time_since_epoch()).count();
    return epoch <= UINT32_MAX ? JSON(epoch) : JSON(nullptr);
}

JSON achievementList(Session& session, const std::string& account, const JSON& options) {
    auto game = member(options, "gameID");
    auto sandbox = member(options, "namespace");
    if (sandbox.empty()) sandbox = member(property(options, "metadata"), "namespace");
    if (sandbox.empty()) sandbox = game;
    if (game.empty() || game.size() > 256 || sandbox.size() > 256) {
        throw Error("invalid_request", "Identificativo Epic Games del gioco non valido.");
    }
    const auto offset = paginationValue(options, "offset", 0, 0);
    const auto limit = std::min(paginationValue(options, "limit", 100, 1), std::size_t{200});
    const auto language = member(options, "language");
    const auto locale = language == "italian" || language == "it" || language.starts_with("it-") ? "it-IT" : "en-US";
    const auto schema = query(session, R"(
        query Achievement($sandboxId: String!, $locale: String!) {
          Achievement {
            productAchievementsRecordBySandbox(sandboxId: $sandboxId, locale: $locale) {
              totalAchievements
              achievements { achievement {
                achievementId name hidden unlockedDisplayName lockedDisplayName
                unlockedDescription lockedDescription unlockedIconLink lockedIconLink
              } }
            }
          }
        })", {{"sandboxId", sandbox}, {"locale", locale}});
    const auto& product = property(property(schema, "Achievement"), "productAchievementsRecordBySandbox");
    const auto& definitions = property(product, "achievements");
    const auto& total = property(product, "totalAchievements");
    if (!definitions.is_array() || definitions.size() > maximumRelationships || !total.is_number_integer() ||
        total != definitions.size() || offset > definitions.size()) {
        throw Error("achievement_schema_unavailable", "Epic Games non ha restituito un elenco completo degli obiettivi.");
    }
    std::map<std::string, const JSON*> ordered;
    for (const auto& item : definitions) {
        const auto& definition = property(item, "achievement");
        auto name = member(definition, "name");
        if (name.empty()) name = member(definition, "achievementId");
        if (name.empty() || name.size() > 1024 || !ordered.emplace(std::move(name), &definition).second) {
            throw Error("achievement_schema_unavailable", "L’elenco degli obiettivi Epic Games contiene dati non validi.");
        }
    }

    JSON personalData;
    if (!ordered.empty()) {
        try {
            personalData = query(session, R"(
                query PlayerAchievement($epicAccountId: String!, $sandboxId: String!) {
                  PlayerAchievement {
                    playerAchievementGameRecordsBySandbox(epicAccountId: $epicAccountId, sandboxId: $sandboxId) {
                      records { totalUnlocked playerAchievements { playerAchievement {
                        unlocked progress unlockDate achievementName
                      } } }
                    }
                  }
                })", {{"epicAccountId", account}, {"sandboxId", sandbox}});
        } catch (const Error& error) {
            if (error.code == "authentication_required" || error.code == "cancelled") throw;
        }
    }
    std::map<std::string, const JSON*> personal;
    const auto& records = property(property(personalData, "PlayerAchievement"), "playerAchievementGameRecordsBySandbox");
    const auto& players = property(records, "records");
    if (players.is_array() && players.size() == 1) {
        const auto& values = property(players.front(), "playerAchievements");
        if (values.is_array() && values.size() <= maximumRelationships) {
            for (const auto& item : values) {
                const auto& state = property(item, "playerAchievement");
                auto name = member(state, "achievementName");
                if (!ordered.contains(name) || !property(state, "unlocked").is_boolean()) continue;
                if (!personal.emplace(std::move(name), &state).second) {
                    personal.clear();
                    break;
                }
            }
        }
    }

    JSON achievements = JSON::array();
    std::size_t index = 0, unlockedCount = 0;
    // Keep the frontend's pagination fence stable across service result order.
    std::uint32_t schemaHash = 2166136261u;
    for (const auto& [name, definition] : ordered) {
        for (const unsigned char byte : name) schemaHash = (schemaHash ^ byte) * 16777619u;
        schemaHash = (schemaHash ^ 0xffu) * 16777619u;
        const auto state = personal.find(name);
        const bool known = state != personal.end();
        const bool unlocked = known && property(*state->second, "unlocked") == true;
        if (unlocked) ++unlockedCount;
        if (index >= offset && index - offset < limit) {
            const bool hidden = property(*definition, "hidden") == true;
            const bool secret = hidden && !unlocked;
            auto label = member(*definition, unlocked ? "unlockedDisplayName" : "lockedDisplayName");
            if (label.empty()) label = name;
            auto desc = member(*definition, unlocked ? "unlockedDescription" : "lockedDescription");
            auto icon = member(*definition, "unlockedIconLink");
            auto lockedIcon = member(*definition, "lockedIconLink");
            JSON progress = unlocked ? JSON(1.0) : JSON(nullptr);
            if (known && !unlocked && property(*state->second, "progress").is_number()) {
                const auto amount = property(*state->second, "progress").get<double>();
                if (amount >= 0.0 && amount <= 100.0 && !secret) progress = amount > 1.0 ? amount / 100.0 : amount;
            }
            achievements.push_back({{"key", index + 1}, {"internalName", name},
                {"name", secret ? "Obiettivo nascosto" : label}, {"description", secret ? "" : desc},
                {"hidden", hidden}, {"stateKnown", known}, {"unlocked", unlocked}, {"progress", progress},
                {"unlockedAt", unlocked ? unlockDate(member(*state->second, "unlockDate")) : JSON(nullptr)},
                {"icon", secret || icon.empty() ? JSON(nullptr) : JSON(icon)},
                {"lockedIcon", secret || lockedIcon.empty() ? JSON(nullptr) : JSON(lockedIcon)}});
        }
        ++index;
    }
    return {{"type", "result"}, {"gameID", game}, {"total", ordered.size()}, {"unlocked", unlockedCount},
        {"offset", offset}, {"hasMore", offset + achievements.size() < ordered.size()},
        {"schemaMatchesState", true}, {"personalStateComplete", personal.size() == ordered.size()},
        {"schemaHash", schemaHash}, {"schemaVersion", 1}, {"achievements", std::move(achievements)}};
}
}

bool isSocialOperation(std::string_view operation) {
    return operation == "friends" || operation == "social_snapshot" || operation == "achievements" ||
        std::ranges::any_of(actions, [operation](const auto& action) { return action.name == operation; });
}

JSON runSocial(Session& session, std::string_view operation, const JSON& options) {
    const auto account = normalizedID(session.accountID());
    if (account.empty()) throw Error("authentication_required", "Accedi con il tuo account Epic Games.");
    if (operation == "achievements") return achievementList(session, account, options);
    if (operation == "friends") {
        const auto offset = paginationValue(options, "offset", 0, 0);
        const auto limit = paginationValue(options, "limit", 1000, 1);
        auto friends = friendList(session, account);
        const auto start = std::min(offset, friends.size());
        const auto end = std::min(start + limit, friends.size());
        return {{"type", "result"}, {"friends", JSON(friends.cbegin() + start, friends.cbegin() + end)},
            {"total", friends.size()}, {"offset", offset}, {"nextOffset", end < friends.size() ? JSON(end) : JSON(nullptr)}};
    }
    if (operation == "social_snapshot") {
        return {{"type", "result"}, {"social", {{"friends", friendList(session, account)}}}};
    }
    const auto action = std::ranges::find_if(actions, [operation](const auto& candidate) { return candidate.name == operation; });
    if (action == actions.end()) throw Error("unsupported_operation", "Operazione social Epic Games non disponibile.");
    const auto target = resolveTarget(session, options, operation);
    if (account == target) throw Error("invalid_request", "Scegli un altro account Epic Games.");
    const auto url = std::string(friendsService) + "/friends/api/v1/" + account + '/' + action->resource + '/' + target;
    const auto response = session.authenticatedHTTP({action->method, url, {}, {}, 65536});
    if (response.status < 200 || response.status >= 300) {
        throw Error("social_request_failed", "Epic Games non ha confermato l’operazione.", response.status);
    }
    return {{"type", "result"}, {"serverAcknowledged", true}};
}
}
