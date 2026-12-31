// SPDX-License-Identifier: GPL-3.0-only
#include <doctest/doctest.h>

#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"
#include "Networking/SteamCMClient.hpp"
#include "Protocol/EMsg.hpp"
#include "Protocol/PacketFraming.hpp"
#include "Social/ChatService.hpp"
#include "Social/GameInvites.hpp"
#include "Social/PrivacySettings.hpp"
#include "Social/RichPresence.hpp"
#include "Social/SocialConfirmation.hpp"

#include "steammessages_clientserver.pb.h"
#include "steammessages_clientserver_2.pb.h"
#include "steammessages_clientserver_friends.pb.h"
#include "steammessages_clientserver_mms.pb.h"
#include "steammessages_friendmessages.steamclient.pb.h"
#include "steammessages_player.steamclient.pb.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace readysteam;
using namespace readysteam::social;

namespace {

constexpr uint64_t kSelfSteamId = 76561198000000001ULL;
constexpr uint64_t kFriendSteamId = 76561198000000002ULL;
constexpr uint64_t kStrangerSteamId = 76561198000000003ULL;
constexpr uint64_t kLobbySteamId =
    (1ULL << 56) | (8ULL << 52) | (0x40000ULL << 32) | 123456ULL;

std::vector<uint8_t> serialize_msg(const google::protobuf::MessageLite& msg) {
    std::vector<uint8_t> out(msg.ByteSizeLong());
    if (!out.empty()) {
        msg.SerializeToArray(out.data(), static_cast<int>(out.size()));
    }
    return out;
}

protocol::DecodedPacket make_proto_packet(
    protocol::EMsg emsg,
    const google::protobuf::MessageLite& msg,
    uint32_t routing_appid = 0,
    std::string_view job_name = {}) {
    protocol::DecodedPacket pkt;
    pkt.emsg = emsg;
    pkt.is_proto = true;
    if (routing_appid != 0) {
        pkt.proto_header.set_routing_appid(routing_appid);
    }
    if (!job_name.empty()) {
        pkt.proto_header.set_target_job_name(std::string(job_name));
    }
    pkt.body = serialize_msg(msg);
    return pkt;
}

} // namespace

TEST_CASE("SocialConfirmation slot reservation, timeout retention, correlation, and reset") {
    SocialConfirmation sc;
    std::atomic<bool> cancel{false};

    // Reserve persona slot
    auto slot1 = sc.begin_persona_name("NewName");
    REQUIRE(slot1 != nullptr);
    CHECK(sc.has_pending_persona());
    CHECK(sc.pending_count() == 1);

    // Concurrent reservation on same target is rejected with awaiting_prior_confirmation
    auto dup = sc.begin_persona_name("AnotherName");
    CHECK(dup == nullptr);
    auto dup_res = sc.wait(dup, std::chrono::milliseconds(50), cancel);
    CHECK(dup_res.error == RS_OK);
    CHECK(dup_res.pending);
    CHECK(!dup_res.server_acknowledged);
    CHECK(!dup_res.request_sent);
    CHECK(dup_res.status == "awaiting_prior_confirmation");

    // Timeout retains the slot so a late callback does not falsely satisfy a new request
    auto timeout_res = sc.wait(slot1, std::chrono::milliseconds(20), cancel);
    CHECK(timeout_res.error == RS_OK);
    CHECK(timeout_res.pending);
    CHECK(timeout_res.request_sent);
    CHECK(!timeout_res.server_acknowledged);
    CHECK(timeout_res.status == "awaiting_server_confirmation");
    CHECK(sc.has_pending_persona());

    // Mismatched persona callback does not free slot
    CHECK_FALSE(sc.on_persona_change("WrongName", 1));
    CHECK(sc.has_pending_persona());

    // Matching persona callback completes and frees slot
    CHECK(sc.on_persona_change("NewName", 1));
    CHECK_FALSE(sc.has_pending_persona());
    CHECK(sc.pending_count() == 0);

    // Friend add & remove slots can be pending independently per target
    auto add_slot = sc.begin_friend_action(RS_FRIEND_ACTION_ADD, kFriendSteamId);
    auto rem_slot = sc.begin_friend_action(RS_FRIEND_ACTION_REMOVE, kStrangerSteamId);
    REQUIRE(add_slot != nullptr);
    REQUIRE(rem_slot != nullptr);
    CHECK(sc.pending_count() == 2);

    // Add confirmed by ClientAddFriendResponse packet
    CMsgClientAddFriendResponse add_resp;
    add_resp.set_steam_id_added(kFriendSteamId);
    add_resp.set_eresult(1);
    CHECK(sc.on_packet(make_proto_packet(protocol::EMsg::ClientAddFriendResponse, add_resp), kSelfSteamId));
    auto add_res = sc.wait(add_slot, std::chrono::milliseconds(50), cancel);
    CHECK(add_res.error == RS_OK);
    CHECK(add_res.server_acknowledged);
    CHECK(add_res.status == "friend_request_acknowledged");

    // Remove confirmed by ClientFriendsList setting relationship to None
    CMsgClientFriendsList list_msg;
    list_msg.set_bincremental(true);
    auto* entry = list_msg.add_friends();
    entry->set_ulfriendid(kStrangerSteamId);
    entry->set_efriendrelationship(RS_FRIEND_REL_NONE);
    CHECK(sc.on_packet(make_proto_packet(protocol::EMsg::ClientFriendsList, list_msg), kSelfSteamId));
    auto rem_res = sc.wait(rem_slot, std::chrono::milliseconds(50), cancel);
    CHECK(rem_res.error == RS_OK);
    CHECK(rem_res.server_acknowledged);
    CHECK(rem_res.status == "relationship_removed");
    CHECK(sc.pending_count() == 0);

    // Reset on disconnect wakes active waiters and clears occupied slots
    auto stuck_slot = sc.begin_persona_name("StuckName");
    REQUIRE(stuck_slot != nullptr);
    std::thread waiter_reset([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        sc.reset();
    });
    auto reset_res = sc.wait(stuck_slot, std::chrono::seconds(2), cancel);
    waiter_reset.join();
    CHECK(reset_res.error == RS_ERR_DISCONNECTED);
    CHECK(sc.pending_count() == 0);
}

TEST_CASE("SocialConfirmation Accept/Decline preconditions and display name validation") {
    CHECK(SocialConfirmation::is_valid_display_name("ReadyPlayer"));
    CHECK_FALSE(SocialConfirmation::is_valid_display_name(""));
    CHECK_FALSE(SocialConfirmation::is_valid_display_name("   \t "));
    CHECK_FALSE(SocialConfirmation::is_valid_display_name("bad\nname"));
    CHECK_FALSE(SocialConfirmation::is_valid_display_name(std::string(129, 'a')));

    networking::SteamCMClient cm;
    SocialConfirmation sc;
    std::atomic<bool> cancel{false};

    auto dummy_rpc = [](std::string_view, std::span<const uint8_t>, protocol::JobRegistry::Callback, std::chrono::milliseconds) -> uint64_t {
        return 1;
    };

    auto accept_res = sc.friend_action(
        cm,
        RS_FRIEND_ACTION_ACCEPT_REQUEST,
        kSelfSteamId,
        kFriendSteamId,
        RS_FRIEND_REL_FRIEND, // not RequestRecipient
        cancel,
        std::chrono::milliseconds(50),
        dummy_rpc);
    CHECK(accept_res.error == RS_ERR_REQUEST_NO_LONGER_PENDING);

    auto decline_res = sc.friend_action(
        cm,
        RS_FRIEND_ACTION_DECLINE_REQUEST,
        kSelfSteamId,
        kFriendSteamId,
        RS_FRIEND_REL_NONE,
        cancel,
        std::chrono::milliseconds(50),
        dummy_rpc);
    CHECK(decline_res.error == RS_ERR_REQUEST_NO_LONGER_PENDING);
}

TEST_CASE("PrivacySettings normalizes ECommunityPrivacy and validates PlayerLinkDetails") {
    CPlayer_GetPrivacySettings_Response priv_resp;
    auto* ps = priv_resp.mutable_privacy_settings();
    ps->set_privacy_state(3);            // ECommunityPrivacy.Public -> RS_PRIVACY_PUBLIC (1)
    ps->set_privacy_state_ownedgames(2); // ECommunityPrivacy.FriendsOnly -> RS_PRIVACY_FRIENDS_ONLY (2)
    ps->set_privacy_state_playtime(1);   // ECommunityPrivacy.Private -> RS_PRIVACY_PRIVATE (3)

    const auto projected = PrivacySettings::project_privacy_settings(priv_resp);
    CHECK(projected.profile_privacy == RS_PRIVACY_PUBLIC);
    CHECK(projected.profile_privacy_known);
    CHECK(projected.game_details_privacy == RS_PRIVACY_FRIENDS_ONLY);
    CHECK(projected.game_details_privacy_known);
    CHECK(projected.playtime_privacy == RS_PRIVACY_PRIVATE);
    CHECK(projected.playtime_privacy_known);

    // Missing fields yield UNKNOWN
    CPlayer_GetPrivacySettings_Response empty_resp;
    const auto unknown_proj = PrivacySettings::project_privacy_settings(empty_resp);
    CHECK(unknown_proj.profile_privacy == RS_PRIVACY_UNKNOWN);
    CHECK_FALSE(unknown_proj.profile_privacy_known);

    // PlayerLinkDetails account mismatch
    CPlayer_GetPlayerLinkDetails_Response link_resp;
    auto* acct = link_resp.add_accounts();
    acct->mutable_public_data()->set_steamid(kFriendSteamId);
    const auto mismatch = PrivacySettings::project_player_link_details(kSelfSteamId, link_resp);
    CHECK(mismatch.error == RS_ERR_ACCOUNT_MISMATCH);

    // Matching self account with private data
    acct->mutable_public_data()->set_steamid(kSelfSteamId);
    acct->mutable_private_data()->set_persona_state(RS_PERSONA_BUSY);
    acct->mutable_private_data()->set_game_id(440);
    acct->mutable_private_data()->set_game_is_private(true);
    acct->mutable_private_data()->set_game_extra_info("Secret Game");
    acct->mutable_private_data()->set_rich_presence_kv("kv");
    const auto ok_link = PrivacySettings::project_player_link_details(kSelfSteamId, link_resp);
    CHECK(ok_link.error == RS_OK);
    CHECK(ok_link.details.private_data_available);
    CHECK(ok_link.details.persona_state == RS_PERSONA_BUSY);
    CHECK(ok_link.details.game_id == 440);
    CHECK(ok_link.details.game_is_private);
    CHECK(ok_link.details.game_name_present);
    CHECK(ok_link.details.rich_presence_present);
}

TEST_CASE("ChatService enforces 4096 UTF-8 byte cap, friend check, rejection mapping, and UUID/ordinal tracking") {
    CHECK(ChatService::is_valid_chat_text(std::string(RS_MAX_CHAT_TEXT_BYTES, 'a')));
    CHECK_FALSE(ChatService::is_valid_chat_text(std::string(RS_MAX_CHAT_TEXT_BYTES + 1, 'a')));
    CHECK_FALSE(ChatService::is_valid_chat_text(""));
    CHECK_FALSE(ChatService::is_valid_chat_text("   \t\n "));
    CHECK_FALSE(ChatService::is_valid_chat_text(std::string_view("hi\0there", 8)));
    CHECK_FALSE(ChatService::is_valid_chat_text("\xFF\xFE")); // invalid UTF-8

    // Multi-byte UTF-8 clipping preserves codepoints and stays <= 4096 bytes
    std::string multi_utf8;
    for (int i = 0; i < 1500; ++i) {
        multi_utf8 += "\xF0\x9F\x98\x80"; // 4-byte emoji (6000 bytes total)
    }
    const std::string clipped = ChatService::clip_utf8(multi_utf8, RS_MAX_CHAT_TEXT_BYTES);
    CHECK(clipped.size() <= RS_MAX_CHAT_TEXT_BYTES);
    CHECK(ChatService::is_valid_utf8(clipped));

    CHECK(ChatService::is_valid_message_uuid("12345678-1234-4234-8234-1234567890ab"));
    CHECK_FALSE(ChatService::is_valid_message_uuid("not-a-uuid"));

    networking::SteamCMClient cm;
    ChatService chat;
    std::atomic<bool> cancel{false};
    auto is_friend = [](uint64_t id) { return id == kFriendSteamId; };

    // Non-friend rejected with RS_ERR_NOT_A_FRIEND
    auto not_friend_send = chat.send_message(
        cm, kSelfSteamId, kStrangerSteamId,
        "12345678-1234-4234-8234-1234567890ab", "hello",
        is_friend, cancel);
    CHECK(not_friend_send.error == RS_ERR_NOT_A_FRIEND);

    // Oversized text rejected before RPC
    auto too_big_send = chat.send_message(
        cm, kSelfSteamId, kFriendSteamId,
        "12345678-1234-4234-8234-1234567890ab",
        std::string(RS_MAX_CHAT_TEXT_BYTES + 1, 'x'),
        is_friend, cancel);
    CHECK(too_big_send.error == RS_ERR_INVALID_ARG);

    // Server rejection maps to RS_ERR_CHAT_SEND_REJECTED and marks UUID failed
    auto reject_rpc = [](std::string_view, std::span<const uint8_t>, protocol::JobRegistry::Callback cb, std::chrono::milliseconds) -> uint64_t {
        protocol::JobResult jr;
        jr.status = protocol::JobStatus::Completed;
        jr.packet.is_proto = true;
        jr.packet.proto_header.set_eresult(static_cast<int32_t>(core::EResult::AccessDenied));
        cb(std::move(jr));
        return 10;
    };
    const std::string uuid1 = "12345678-1234-4234-8234-1234567890ab";
    auto rejected = chat.send_message(
        cm, kSelfSteamId, kFriendSteamId, uuid1, "hello", is_friend, cancel,
        std::chrono::seconds(5), reject_rpc);
    CHECK(rejected.error == RS_ERR_CHAT_SEND_REJECTED);
    auto tracked1 = chat.lookup_tracked(uuid1);
    REQUIRE(tracked1.has_value());
    CHECK(tracked1->state == RS_CHAT_STATE_FAILED);

    // Successful send tracks UUID and ordinal
    auto ok_rpc = [](std::string_view, std::span<const uint8_t>, protocol::JobRegistry::Callback cb, std::chrono::milliseconds) -> uint64_t {
        CFriendMessages_SendMessage_Response resp;
        resp.set_server_timestamp(1700000100);
        resp.set_ordinal(7);
        resp.set_message_without_bb_code("hello");

        protocol::JobResult jr;
        jr.status = protocol::JobStatus::Completed;
        jr.packet.is_proto = true;
        jr.packet.proto_header.set_eresult(1);
        jr.packet.body = serialize_msg(resp);
        cb(std::move(jr));
        return 11;
    };
    const std::string uuid2 = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee";
    auto sent = chat.send_message(
        cm, kSelfSteamId, kFriendSteamId, uuid2, "hello", is_friend, cancel,
        std::chrono::seconds(5), ok_rpc);
    CHECK(sent.error == RS_OK);
    CHECK(sent.server_acknowledged);
    CHECK(sent.message.ordinal == 7);
    CHECK(chat.last_ordinal(kFriendSteamId) == 7);
    auto tracked2 = chat.lookup_tracked(uuid2);
    REQUIRE(tracked2.has_value());
    CHECK(tracked2->state == RS_CHAT_STATE_SERVER_CONFIRMED);
    CHECK(tracked2->ordinal == 7);

    for (bool status_present : {false, true}) {
        unsigned writes = 0;
        const auto incomplete_rpc = [&](std::string_view, std::span<const uint8_t>, protocol::JobRegistry::Callback cb,
                                        std::chrono::milliseconds) -> uint64_t {
            ++writes;
            protocol::JobResult jr;
            jr.status = protocol::JobStatus::Completed;
            jr.packet.is_proto = true;
            if (status_present) jr.packet.proto_header.set_eresult(1);
            cb(std::move(jr));
            return 12;
        };
        const std::string uuid = status_present ? "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeeb" : "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeea";
        const auto unconfirmed = chat.send_message(cm, kSelfSteamId, kFriendSteamId, uuid, "hello", is_friend,
                                                   cancel, std::chrono::seconds(5), incomplete_rpc);
        CHECK(unconfirmed.error == RS_ERR_PROTOCOL);
        CHECK_FALSE(unconfirmed.server_acknowledged);
        CHECK(writes == 1);
        const auto tracked = chat.lookup_tracked(uuid);
        REQUIRE(tracked.has_value());
        CHECK(tracked->state == RS_CHAT_STATE_UNCONFIRMED);
    }

    // Incoming notification: chat message & typing, dropping non-friends
    CFriendMessages_IncomingMessage_Notification notif;
    notif.set_steamid_friend(kFriendSteamId);
    notif.set_chat_entry_type(2); // Typing
    IncomingChatEvent ev;
    CHECK(chat.on_packet(
        kSelfSteamId,
        make_proto_packet(protocol::EMsg::ServiceMethodSendToClient, notif, 0, "FriendMessagesClient.IncomingMessage#1"),
        is_friend,
        ev));
    CHECK(ev.is_typing);
    CHECK(ev.friend_steam_id == kFriendSteamId);

    notif.set_chat_entry_type(1); // ChatMsg
    notif.set_message("incoming hi");
    notif.set_rtime32_server_timestamp(1700000200);
    notif.set_ordinal(9);
    CHECK(chat.on_packet(
        kSelfSteamId,
        make_proto_packet(protocol::EMsg::ServiceMethodSendToClient, notif, 0, "FriendMessagesClient.IncomingMessage#1"),
        is_friend,
        ev));
    CHECK_FALSE(ev.is_typing);
    CHECK(ev.message.text == "incoming hi");
    CHECK(chat.last_ordinal(kFriendSteamId) == 9);

    // Stranger dropped
    notif.set_steamid_friend(kStrangerSteamId);
    CHECK_FALSE(chat.on_packet(
        kSelfSteamId,
        make_proto_packet(protocol::EMsg::ServiceMethodSendToClient, notif, 0, "FriendMessagesClient.IncomingMessage#1"),
        is_friend,
        ev));
}

TEST_CASE("RichPresence caches friend KVs and extracts connect string") {
    RichPresence rp;
    auto is_friend = [](uint64_t id) { return id == kFriendSteamId; };

    CMsgClientRichPresenceInfo info;
    auto* item = info.add_rich_presence();
    item->set_steamid_user(kFriendSteamId);
    auto* kv1 = item->add_rich_presense();
    kv1->set_key("status");
    kv1->set_value("In Match");
    auto* kv2 = item->add_rich_presense();
    kv2->set_key("connect");
    kv2->set_value("+connect 192.0.2.10:27015");
    auto* bad_kv = item->add_rich_presense();
    bad_kv->set_key("bad\nkey");
    bad_kv->set_value("ignored");

    // Stranger entry ignored
    auto* stranger = info.add_rich_presence();
    stranger->set_steamid_user(kStrangerSteamId);
    auto* skv = stranger->add_rich_presense();
    skv->set_key("connect");
    skv->set_value("+connect 192.0.2.99:27015");

    const auto accepted = rp.on_packet(
        kSelfSteamId,
        make_proto_packet(protocol::EMsg::ClientRichPresenceInfo, info, 730),
        is_friend);
    REQUIRE(accepted.size() == 1);
    CHECK(accepted[0].friend_steam_id == kFriendSteamId);
    CHECK(accepted[0].app_id == 730);
    CHECK(rp.get_connect_string(730, kFriendSteamId) == std::string("+connect 192.0.2.10:27015"));
    CHECK_FALSE(rp.get_entry(730, kStrangerSteamId).has_value());

    // Self invalidation clears self entries only
    CMsgClientRichPresenceInfo self_info;
    auto* self_item = self_info.add_rich_presence();
    self_item->set_steamid_user(kSelfSteamId);
    auto* self_kv = self_item->add_rich_presense();
    self_kv->set_key("connect");
    self_kv->set_value("+connect 192.0.2.20:27015");
    rp.on_packet(
        kSelfSteamId,
        make_proto_packet(protocol::EMsg::ClientRichPresenceInfo, self_info, 730),
        is_friend);
    auto join_state = rp.get_game_join_state(nullptr, kSelfSteamId, 730, true);
    CHECK(join_state.state.join_available);
    rp.invalidate_self(kSelfSteamId);
    auto join_state_after = rp.get_game_join_state(nullptr, kSelfSteamId, 730, true);
    CHECK_FALSE(join_state_after.state.join_available);
    CHECK(join_state_after.state.response_pending);
    CHECK(rp.get_connect_string(730, kFriendSteamId).has_value());
}

TEST_CASE("GameInvites handles game/lobby invites, expiry, dismiss, and safe prepare_join sanitization") {
    int64_t fake_now = 1700000000;
    GameInvites invites(nullptr, [&]() { return fake_now; });
    auto is_friend = [](uint64_t id) { return id == kFriendSteamId; };

    // Receive valid game invite
    CMsgClientInviteToGame game_pkt;
    game_pkt.set_steam_id_src(kFriendSteamId);
    game_pkt.set_steam_id_dest(kSelfSteamId);
    game_pkt.set_connect_string("+connect 192.0.2.50:27015 +password secret");
    GameInviteRecord stored_game;
    REQUIRE(invites.on_packet(
        kSelfSteamId,
        make_proto_packet(protocol::EMsg::ClientInviteToGame, game_pkt, 730),
        is_friend,
        stored_game));
    CHECK_FALSE(stored_game.invite_id.empty());
    CHECK(stored_game.app_id == 730);
    CHECK(stored_game.kind == RS_INVITE_KIND_GAME);

    // Duplicate invite is deduplicated
    GameInviteRecord dup_game;
    CHECK_FALSE(invites.on_packet(
        kSelfSteamId,
        make_proto_packet(protocol::EMsg::ClientInviteToGame, game_pkt, 730),
        is_friend,
        dup_game));

    // prepare_join extracts validated argument tokens safely
    const auto prep_ok = invites.prepare_join(stored_game.invite_id);
    CHECK(prep_ok.error == RS_OK);
    CHECK(prep_ok.requires_explicit_launch);
    CHECK_FALSE(prep_ok.delivered_to_running_game);
    REQUIRE(prep_ok.launch_arguments.size() == 4);
    CHECK(prep_ok.launch_arguments[0] == "+connect");
    CHECK(prep_ok.launch_arguments[1] == "192.0.2.50:27015");
    CHECK(prep_ok.launch_arguments[2] == "+password");
    CHECK(prep_ok.launch_arguments[3] == "secret");

    // Receive valid lobby invite
    CMsgClientMMSInviteToLobby lobby_pkt;
    lobby_pkt.set_app_id(440);
    lobby_pkt.set_steam_id_lobby(kLobbySteamId);
    lobby_pkt.set_steam_id_user_invited(kSelfSteamId);
    GameInviteRecord stored_lobby;
    REQUIRE(invites.on_packet(
        kSelfSteamId,
        make_proto_packet(protocol::EMsg::ClientMMSInviteToLobby, lobby_pkt),
        is_friend,
        stored_lobby));
    const auto lobby_join = invites.prepare_join(stored_lobby.invite_id);
    CHECK(lobby_join.error == RS_OK);
    REQUIRE(lobby_join.launch_arguments.size() == 2);
    CHECK(lobby_join.launch_arguments[0] == "+connect_lobby");
    CHECK(lobby_join.launch_arguments[1] == std::to_string(kLobbySteamId));

    // Shell injection payloads are rejected by prepare_join / extract_launch_arguments
    const char* hostile_connects[] = {
        "+connect 127.0.0.1:27015; rm -rf /",
        "+connect $(whoami)",
        "+connect `id`",
        "+connect 127.0.0.1:27015 && calc",
        "+connect 127.0.0.1:27015 | sh",
        "+connect \"127.0.0.1:27015\"",
        "-exec evil.cfg",
        "+connect ../etc/passwd",
        "+connect 127.0.0.1:27015 > /tmp/x",
    };
    for (const char* hostile : hostile_connects) {
        GameInviteRecord bad;
        bad.app_id = 730;
        bad.kind = RS_INVITE_KIND_GAME;
        bad.connect_string = hostile;
        std::vector<std::string> args;
        CHECK_FALSE(GameInvites::extract_launch_arguments(bad, args));
    }

    // Bare host:port normalizes to +connect <host:port>
    GameInviteRecord bare;
    bare.app_id = 730;
    bare.kind = RS_INVITE_KIND_GAME;
    bare.connect_string = "198.51.100.7:27015";
    std::vector<std::string> bare_args;
    REQUIRE(GameInvites::extract_launch_arguments(bare, bare_args));
    CHECK(bare_args == std::vector<std::string>{"+connect", "198.51.100.7:27015"});

    // Dismiss invite removes it
    CHECK(invites.dismiss_invite(stored_lobby.invite_id).error == RS_OK);
    CHECK(invites.dismiss_invite(stored_lobby.invite_id).error == RS_ERR_INVITE_EXPIRED);

    // Expiry after > 600s
    fake_now += 601;
    CHECK(invites.prepare_join(stored_game.invite_id).error == RS_ERR_INVITE_EXPIRED);
    CHECK(invites.snapshot().empty());
}
