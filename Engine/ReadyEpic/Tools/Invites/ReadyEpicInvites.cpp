// SPDX-License-Identifier: GPL-3.0-only
// One process per Epic login. EOS owns transport, consent and its token cache.
// All SDK calls and callbacks run on the same thread as EOS_Platform_Tick.
#include <eos_sdk.h>
#include <eos_version.h>
#include <eos_auth.h>
#include <eos_connect.h>
#include <eos_sessions.h>
#include <eos_lobby.h>
#include <eos_custominvites.h>
#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <vector>
#include <cstring>
#include <CoreFoundation/CoreFoundation.h>
#include <nlohmann/json.hpp>
#include <chrono>
#include <cstdio>
#include <deque>
#include <iostream>
#include <poll.h>
#include <set>
#include <string>
#include <unistd.h>
#include <thread>
#include <string_view>

std::string readDeployment(const std::string& deployment);

namespace {
using JSON = nlohmann::json;
using Clock = std::chrono::steady_clock;

void send(const char *state) {
    std::cout << JSON{{"state",state}}.dump() << std::endl;
}

std::string identifier(EOS_EpicAccountId id) {
    char text[EOS_EPICACCOUNTID_MAX_LENGTH + 1]{};
    int32_t size = sizeof text;
    if (!id || EOS_EpicAccountId_ToString(id, text, &size) != EOS_EResult::EOS_Success) return {};
    return text;
}

// Invitations are notifications, never launch instructions. Keep the opaque
// invite ID in the SDK process and never inspect a custom invite's payload.
std::string fingerprint(const char *kind, const char *invite) {
    const std::string input = std::string(kind) + ":" + invite;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(input.data(), static_cast<CC_LONG>(input.size()), digest);
    const char *hex = "0123456789abcdef";
    std::string result;
    for (auto byte : digest) {
        result.push_back(hex[byte >> 4]);
        result.push_back(hex[byte & 15]);
    }
    return result;
}

struct Pending {
    EOS_ProductUserId recipient, sender;
    const char *kind;
    std::string key;
    Clock::time_point deadline;
};

struct Social {
    EOS_HAuth auth;
    EOS_HConnect connect;
    EOS_HLobby lobby;
    EOS_HSessions sessions;
    EOS_HCustomInvites custom;
    std::string expected;
    EOS_EpicAccountId local{};
    EOS_ProductUserId productUser{};
    EOS_NotificationId lobbySub{}, sessionSub{}, customSub{}, renewalSub{};
    bool allowCreate = false, renewing = false, mapping = false;
    const char *failure = nullptr;
    std::deque<Pending> pending;
    std::deque<std::string> delivered;
    std::set<EOS_ProductUserId> requested;

    void receive(EOS_ProductUserId recipient, EOS_ProductUserId sender, const char *kind, const char *invite) {
        if (!recipient || (productUser && recipient != productUser) || !invite || !*invite ||
            strnlen(invite,1025) > 1024) return;
        auto key = fingerprint(kind,invite);
        if (std::ranges::find(delivered,key) != delivered.end()) return;
        for (auto& item : pending) {
            if (item.recipient == recipient && item.key == key) {
                if (sender) item.sender = sender;
                return;
            }
        }
        if (pending.size() >= 128) {
            requested.erase(pending.front().sender);
            pending.pop_front();
        }
        pending.push_back({recipient,sender,kind,std::move(key),Clock::now()+std::chrono::seconds(3)});
    }

    // Install all listeners before login. EOS may report queued invites while
    // logging in. tick() releases them only after checking BOTH user IDs.
    void subscribe() {
        EOS_Lobby_AddNotifyLobbyInviteReceivedOptions l{};
        l.ApiVersion = EOS_LOBBY_ADDNOTIFYLOBBYINVITERECEIVED_API_LATEST;
        lobbySub = EOS_Lobby_AddNotifyLobbyInviteReceived(lobby,&l,this,
            [](const EOS_Lobby_LobbyInviteReceivedCallbackInfo *e) {
                static_cast<Social *>(e->ClientData)->receive(e->LocalUserId,e->TargetUserId,"lobby",e->InviteId);
            });
        EOS_Sessions_AddNotifySessionInviteReceivedOptions s{};
        s.ApiVersion = EOS_SESSIONS_ADDNOTIFYSESSIONINVITERECEIVED_API_LATEST;
        sessionSub = EOS_Sessions_AddNotifySessionInviteReceived(sessions,&s,this,
            [](const EOS_Sessions_SessionInviteReceivedCallbackInfo *e) {
                static_cast<Social *>(e->ClientData)->receive(e->LocalUserId,e->TargetUserId,"session",e->InviteId);
            });
        EOS_CustomInvites_AddNotifyCustomInviteReceivedOptions c{};
        c.ApiVersion = EOS_CUSTOMINVITES_ADDNOTIFYCUSTOMINVITERECEIVED_API_LATEST;
        customSub = EOS_CustomInvites_AddNotifyCustomInviteReceived(custom,&c,this,
            [](const EOS_CustomInvites_OnCustomInviteReceivedCallbackInfo *e) {
                static_cast<Social *>(e->ClientData)->receive(e->LocalUserId,e->TargetUserId,"custom",e->CustomInviteId);
            });
        EOS_Connect_AddNotifyAuthExpirationOptions expiry{};
        expiry.ApiVersion = EOS_CONNECT_ADDNOTIFYAUTHEXPIRATION_API_LATEST;
        renewalSub = EOS_Connect_AddNotifyAuthExpiration(connect,&expiry,this,
            [](const EOS_Connect_AuthExpirationCallbackInfo *e) {
                auto& self = *static_cast<Social *>(e->ClientData);
                if (self.productUser && self.productUser == e->LocalUserId) self.connectAccount();
            });
        if (!lobbySub || !sessionSub || !customSub || !renewalSub) failure = "unavailable";
    }

    void unsubscribe() {
        if (lobbySub) EOS_Lobby_RemoveNotifyLobbyInviteReceived(lobby,lobbySub);
        if (sessionSub) EOS_Sessions_RemoveNotifySessionInviteReceived(sessions,sessionSub);
        if (customSub) EOS_CustomInvites_RemoveNotifyCustomInviteReceived(custom,customSub);
        if (renewalSub) EOS_Connect_RemoveNotifyAuthExpiration(connect,renewalSub);
    }

    void login(bool interactive) {
        EOS_Auth_Credentials credentials{};
        credentials.ApiVersion = EOS_AUTH_CREDENTIALS_API_LATEST;
        credentials.Type = interactive ? EOS_ELoginCredentialType::EOS_LCT_AccountPortal
                                       : EOS_ELoginCredentialType::EOS_LCT_PersistentAuth;
        EOS_Auth_LoginOptions options{};
        options.ApiVersion = EOS_AUTH_LOGIN_API_LATEST;
        options.Credentials = &credentials;
        options.ScopeFlags = EOS_EAuthScopeFlags::EOS_AS_BasicProfile;
        EOS_Auth_Login(auth,&options,this,[](const EOS_Auth_LoginCallbackInfo *info) {
            auto& self = *static_cast<Social *>(info->ClientData);
            if (info->ResultCode != EOS_EResult::EOS_Success) { self.failure = "loginRequired"; return; }
            if (identifier(info->LocalUserId) != self.expected) { self.failure = "wrongAccount"; return; }
            self.local = info->LocalUserId;
            self.connectAccount();
        });
    }

    void connectAccount() {
        if (renewing || !local) return;
        EOS_Auth_CopyIdTokenOptions copy{};
        copy.ApiVersion = EOS_AUTH_COPYIDTOKEN_API_LATEST;
        copy.AccountId = local;
        EOS_Auth_IdToken *token = nullptr;
        if (EOS_Auth_CopyIdToken(auth,&copy,&token) != EOS_EResult::EOS_Success || !token) {
            failure = "loginRequired";
            return;
        }
        EOS_Connect_Credentials credentials{};
        credentials.ApiVersion = EOS_CONNECT_CREDENTIALS_API_LATEST;
        credentials.Type = EOS_EExternalCredentialType::EOS_ECT_EPIC_ID_TOKEN;
        credentials.Token = token->JsonWebToken;
        EOS_Connect_LoginOptions options{};
        options.ApiVersion = EOS_CONNECT_LOGIN_API_LATEST;
        options.Credentials = &credentials;
        renewing = true;
        EOS_Connect_Login(connect,&options,this,[](const EOS_Connect_LoginCallbackInfo *info) {
            auto& self = *static_cast<Social *>(info->ClientData);
            self.renewing = false;
            if (info->ResultCode == EOS_EResult::EOS_InvalidUser && info->ContinuanceToken && !self.productUser) {
                if (!self.allowCreate) { self.failure = "needsUser"; return; }
                EOS_Connect_CreateUserOptions create{};
                create.ApiVersion = EOS_CONNECT_CREATEUSER_API_LATEST;
                create.ContinuanceToken = info->ContinuanceToken;
                EOS_Connect_CreateUser(self.connect,&create,&self,[](const EOS_Connect_CreateUserCallbackInfo *done) {
                    static_cast<Social *>(done->ClientData)->connected(done->ResultCode,done->LocalUserId);
                });
            } else self.connected(info->ResultCode,info->LocalUserId);
        });
        EOS_Auth_IdToken_Release(token);
    }

    void connected(EOS_EResult result, EOS_ProductUserId user) {
        if (result != EOS_EResult::EOS_Success || !user) { failure = "unavailable"; return; }
        if (productUser && user != productUser) { failure = "wrongAccount"; return; }
        const bool firstLogin = !productUser;
        productUser = user;
        send("live");
        if (firstLogin) queryPending();
    }

    // Per-deployment snapshots close the startup gap for lobbies and sessions.
    // EOS delivers custom invites via the listener registered before login.
    // A snapshot ID may not include a sender. Prefer the corresponding live
    // notification and never turn IDs from this cache into launch parameters.
    void queryPending() {
        EOS_Lobby_QueryInvitesOptions l{};
        l.ApiVersion = EOS_LOBBY_QUERYINVITES_API_LATEST;
        l.LocalUserId = productUser;
        EOS_Lobby_QueryInvites(lobby, &l, this, [](const EOS_Lobby_QueryInvitesCallbackInfo *info) {
            auto& self = *static_cast<Social *>(info->ClientData);
            if (info->ResultCode != EOS_EResult::EOS_Success || info->LocalUserId != self.productUser) return;
            EOS_Lobby_GetInviteCountOptions count{};
            count.ApiVersion = EOS_LOBBY_GETINVITECOUNT_API_LATEST;
            count.LocalUserId = self.productUser;
            EOS_Lobby_GetInviteIdByIndexOptions entry{};
            entry.ApiVersion = EOS_LOBBY_GETINVITEIDBYINDEX_API_LATEST;
            entry.LocalUserId = self.productUser;
            auto n = EOS_Lobby_GetInviteCount(self.lobby, &count);
            for (entry.Index = 0; entry.Index < n && entry.Index < 128; ++entry.Index) {
                char id[EOS_LOBBY_INVITEID_MAX_LENGTH+1]{};
                int32_t size = sizeof id;
                if (EOS_Lobby_GetInviteIdByIndex(self.lobby,&entry,id,&size) == EOS_EResult::EOS_Success)
                    self.receive(self.productUser,nullptr,"lobby",id);
            }
        });
        EOS_Sessions_QueryInvitesOptions s{};
        s.ApiVersion = EOS_SESSIONS_QUERYINVITES_API_LATEST;
        s.LocalUserId = productUser;
        EOS_Sessions_QueryInvites(sessions, &s, this, [](const EOS_Sessions_QueryInvitesCallbackInfo *info) {
            auto& self = *static_cast<Social *>(info->ClientData);
            if (info->ResultCode != EOS_EResult::EOS_Success || info->LocalUserId != self.productUser) return;
            EOS_Sessions_GetInviteCountOptions count{};
            count.ApiVersion = EOS_SESSIONS_GETINVITECOUNT_API_LATEST;
            count.LocalUserId = self.productUser;
            EOS_Sessions_GetInviteIdByIndexOptions entry{};
            entry.ApiVersion = EOS_SESSIONS_GETINVITEIDBYINDEX_API_LATEST;
            entry.LocalUserId = self.productUser;
            auto n = EOS_Sessions_GetInviteCount(self.sessions, &count);
            for (entry.Index = 0; entry.Index < n && entry.Index < 128; ++entry.Index) {
                char id[EOS_SESSIONS_INVITEID_MAX_LENGTH+1]{};
                int32_t size = sizeof id;
                if (EOS_Sessions_GetInviteIdByIndex(self.sessions,&entry,id,&size) == EOS_EResult::EOS_Success)
                    self.receive(self.productUser,nullptr,"session",id);
            }
        });
    }

    std::string epicSender(EOS_ProductUserId sender) const {
        if (!sender) return {};
        EOS_Connect_GetProductUserIdMappingOptions options{};
        options.ApiVersion = EOS_CONNECT_GETPRODUCTUSERIDMAPPING_API_LATEST;
        options.LocalUserId = productUser;
        options.TargetProductUserId = sender;
        options.AccountIdType = EOS_EExternalAccountType::EOS_EAT_EPIC;
        char id[EOS_EPICACCOUNTID_MAX_LENGTH+1]{};
        int32_t size = sizeof id;
        if (EOS_Connect_GetProductUserIdMapping(connect,&options,id,&size) != EOS_EResult::EOS_Success) return {};
        return id;
    }

    void tick() {
        if (failure || !local) return;
        if (EOS_Auth_GetLoginStatus(auth,local) != EOS_ELoginStatus::EOS_LS_LoggedIn ||
            (productUser && EOS_Connect_GetLoginStatus(connect,productUser) != EOS_ELoginStatus::EOS_LS_LoggedIn)) {
            failure = "loginRequired";
            return;
        }
        if (!productUser) return;
        std::vector<EOS_ProductUserId> lookup;
        for (auto i = pending.begin(); i != pending.end();) {
            if (i->recipient != productUser) { i = pending.erase(i); continue; }
            if (!i->sender && Clock::now() < i->deadline) { ++i; continue; }
            auto sender = epicSender(i->sender);
            if (sender.empty() && i->sender && Clock::now() < i->deadline) {
                if (!mapping && lookup.size() < 16 && requested.insert(i->sender).second) lookup.push_back(i->sender);
                ++i;
                continue;
            }
            JSON event{{"state","invite"},{"kind",i->kind},{"key",i->key}};
            if (!sender.empty()) event["sender"] = sender;
            std::cout << event.dump() << std::endl;
            if (delivered.size() >= 256) delivered.pop_front();
            delivered.push_back(i->key);
            requested.erase(i->sender);
            i = pending.erase(i);
        }
        if (!lookup.empty()) {
            EOS_Connect_QueryProductUserIdMappingsOptions options{};
            options.ApiVersion = EOS_CONNECT_QUERYPRODUCTUSERIDMAPPINGS_API_LATEST;
            options.LocalUserId = productUser;
            options.ProductUserIds = lookup.data();
            options.ProductUserIdCount = static_cast<uint32_t>(lookup.size());
            mapping = true;
            EOS_Connect_QueryProductUserIdMappings(connect,&options,this,
                [](const EOS_Connect_QueryProductUserIdMappingsCallbackInfo *info) {
                    static_cast<Social *>(info->ClientData)->mapping = false;
                });
        }
    }
};
}

int main(int argc, char **argv) try {
    EOS_InitializeOptions init{};
    init.ApiVersion = EOS_INITIALIZE_API_LATEST;
    init.ProductName = "Ready";
    init.ProductVersion = "1.0";
    if (argc == 2 && std::string_view(argv[1]) == "--sdk-check") {
        if (EOS_Initialize(&init) != EOS_EResult::EOS_Success) return 1;
        std::cout << EOS_GetVersion() << std::endl;
        return EOS_Shutdown() == EOS_EResult::EOS_Success ? 0 : 1;
    }
    // One bounded request followed by an open pipe. EOF terminates the worker
    // even if the launcher exits before it can shut the helper down.
    char request[256]{};
    if (!std::cin.getline(request, sizeof request)) return 1;
    auto input = JSON::parse(request);
    auto expected = input.at("account").get<std::string>();
    if (expected.size() != 32 || expected.find_first_not_of("0123456789abcdef") != std::string::npos) return 1;
    const auto deployment = input.value("deployment", std::string{});
    if (deployment.size() > EOS_PLATFORM_OPTIONS_DEPLOYMENTID_MAX_LENGTH ||
        deployment.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
        return 1;
    const auto config = JSON::parse(readDeployment(deployment),nullptr,false);
    for (auto key : {"productID","sandboxID","deploymentID","clientID","clientSecret"}) {
        if (!config.is_object() || !config.contains(key) || !config.at(key).is_string()) {
            send("configuration"); return 1;
        }
        const auto& text = config.at(key).get_ref<const std::string&>();
        if (text.empty() || text.size() > 4096 || text.find('\0') != std::string::npos) {
            send("configuration"); return 1;
        }
    }
    if (!deployment.empty() && config.at("deploymentID") != deployment) {
        send("configuration"); return 1;
    }
    if (EOS_Initialize(&init) != EOS_EResult::EOS_Success) { send("unavailable"); return 1; }
    EOS_Platform_Options options{};
    options.ApiVersion = EOS_PLATFORM_OPTIONS_API_LATEST;
    auto field = [&](const char *key) { return config.at(key).get_ref<const std::string&>().c_str(); };
    options.ProductId = field("productID");
    options.SandboxId = field("sandboxID");
    options.DeploymentId = field("deploymentID");
    options.ClientCredentials.ClientId = field("clientID");
    options.ClientCredentials.ClientSecret = field("clientSecret");
    options.Flags = EOS_PF_DISABLE_OVERLAY;
    auto platform = EOS_Platform_Create(&options);
    if (!platform) { send("configuration"); EOS_Shutdown(); return 1; }
    Social social{EOS_Platform_GetAuthInterface(platform), EOS_Platform_GetConnectInterface(platform),
                  EOS_Platform_GetLobbyInterface(platform), EOS_Platform_GetSessionsInterface(platform),
                  EOS_Platform_GetCustomInvitesInterface(platform), expected};
    social.allowCreate = input.value("createUser", false) && input.value("interactive", false);
    if (!social.auth || !social.connect || !social.lobby || !social.sessions || !social.custom)
        social.failure = "unavailable";
    else {
        social.subscribe();
        if (!social.failure) social.login(input.value("interactive", false));
    }
    const auto deadline = Clock::now() + std::chrono::minutes(3);
    pollfd inputPipe{STDIN_FILENO,POLLIN,0};
    while (!social.failure && poll(&inputPipe,1,0) == 0) {
        EOS_Platform_Tick(platform);
        social.tick();
        if (!social.productUser && Clock::now() > deadline) social.failure = "loginRequired";
        auto next = Clock::now() + std::chrono::milliseconds(30);
        CFRunLoopRunInMode(kCFRunLoopDefaultMode,0.03,false);
        std::this_thread::sleep_until(next);
    }
    if (social.failure) send(social.failure);
    social.unsubscribe();
    EOS_Platform_Release(platform);
    EOS_Shutdown();
    return social.failure ? 1 : 0;
} catch (...) {
    send("unavailable");
    return 1;
}
