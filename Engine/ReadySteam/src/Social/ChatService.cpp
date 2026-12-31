// SPDX-License-Identifier: GPL-3.0-only
#include "Social/ChatService.hpp"

#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <condition_variable>
#include <unordered_set>

namespace readysteam::social {

namespace {

constexpr int32_t kChatEntryTypeChatMsg = 1;
constexpr int32_t kChatEntryTypeTyping = 2;

struct ChatRpcWait {
    std::mutex mutex;
    std::condition_variable cv;
    bool done{false};
    protocol::JobResult result;
};

bool serialize_proto(const google::protobuf::MessageLite& msg, std::vector<uint8_t>& out) {
    const size_t size = msg.ByteSizeLong();
    out.resize(size);
    if (size == 0) {
        return true;
    }
    return msg.SerializeToArray(out.data(), static_cast<int>(size));
}

uint64_t individual_steam_id_from_account(uint32_t account_id) noexcept {
    // Public universe (1), Individual account type (1), Desktop instance (1)
    return (0x01100001ULL << 32) | static_cast<uint64_t>(account_id);
}

rs_result_info_t map_chat_rpc_failure(
    const protocol::JobResult& jr,
    rs_error_t default_error,
    std::string_view detail_code) noexcept {
    switch (jr.status) {
        case protocol::JobStatus::TimedOut:
            return core::make_result_info(default_error, 0, RS_FAIL_REASON_UM_TIMEOUT, 0, detail_code);
        case protocol::JobStatus::RemoteFailed:
            return core::make_result_info(default_error, 0, RS_FAIL_REASON_UM_JOB_FAILED, 0, detail_code);
        case protocol::JobStatus::Cancelled:
            return core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_UM_JOB_CANCELLED, 0, detail_code);
        case protocol::JobStatus::Disconnected:
            return core::make_result_info(RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_UM_JOB_CANCELLED, 0, detail_code);
        case protocol::JobStatus::Completed:
            return core::make_ok_result_info();
    }
    return core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, detail_code);
}

bool execute_chat_rpc(
    networking::SteamCMClient& cm_client,
    uint64_t expected_account,
    std::string_view method_name,
    const google::protobuf::MessageLite& req,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const ChatService::RpcSender& custom_rpc,
    protocol::JobResult& out_jr,
    rs_result_info_t& out_error,
    rs_error_t failure_error,
    std::string_view detail_code) {
    if (cancel_flag.load(std::memory_order_acquire)) {
        out_error = core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        return false;
    }
    if (!custom_rpc && (!cm_client.is_connected() || !core::is_valid_individual_steam_id(cm_client.steam_id()))) {
        out_error = core::make_result_info(RS_ERR_NOT_ONLINE, 0, RS_FAIL_REASON_NONE, 0, "not_online");
        return false;
    }
    if (!custom_rpc && cm_client.steam_id() != expected_account) {
        out_error = core::make_result_info(RS_ERR_ACCOUNT_MISMATCH, 0, RS_FAIL_REASON_NONE, 0, "account_changed");
        return false;
    }

    std::vector<uint8_t> bytes;
    if (!serialize_proto(req, bytes)) {
        out_error = core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "serialize_failed");
        return false;
    }

    auto wait = std::make_shared<ChatRpcWait>();
    const auto effective_timeout = timeout.count() > 0 ? timeout : std::chrono::seconds(15);
    auto cb = [wait](protocol::JobResult&& jr) {
        std::lock_guard<std::mutex> lk(wait->mutex);
        wait->result = std::move(jr);
        wait->done = true;
        wait->cv.notify_all();
    };

    if (!custom_rpc && cm_client.steam_id() != expected_account) {
        out_error = core::make_result_info(RS_ERR_ACCOUNT_MISMATCH, 0, RS_FAIL_REASON_NONE, 0, "account_changed");
        return false;
    }
    const uint64_t job_id = custom_rpc
        ? custom_rpc(method_name, bytes, std::move(cb), effective_timeout)
        : cm_client.send_service_method(method_name, bytes, true, std::move(cb), effective_timeout);

    if (job_id == protocol::kInvalidJobId) {
        out_error = core::make_result_info(RS_ERR_NETWORK, 0, RS_FAIL_REASON_NONE, 0, detail_code);
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + effective_timeout + std::chrono::seconds(1);
    std::unique_lock<std::mutex> lk(wait->mutex);
    while (!wait->done) {
        if (cancel_flag.load(std::memory_order_acquire)) {
            lk.unlock();
            if (!custom_rpc) {
                cm_client.cancel_job(job_id);
            }
            out_error = core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            lk.unlock();
            if (!custom_rpc) {
                cm_client.cancel_job(job_id);
            }
            out_error = core::make_result_info(failure_error, 0, RS_FAIL_REASON_UM_TIMEOUT, 0, detail_code);
            return false;
        }
        wait->cv.wait_for(lk, std::min(
            std::chrono::milliseconds(25),
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)));
    }

    out_jr = std::move(wait->result);
    if (out_jr.status != protocol::JobStatus::Completed) {
        out_error = map_chat_rpc_failure(out_jr, failure_error, detail_code);
        return false;
    }

    if (!custom_rpc && cm_client.steam_id() != expected_account) {
        out_error = core::make_result_info(RS_ERR_ACCOUNT_MISMATCH, 0, RS_FAIL_REASON_NONE, 0, "account_changed");
        return false;
    }
    if (failure_error == RS_ERR_CHAT_SEND_REJECTED && !out_jr.packet.proto_header.has_eresult()) {
        out_error = core::make_result_info(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "chat_send_unconfirmed");
        return false;
    }
    const auto eresult = out_jr.packet.proto_header.has_eresult()
        ? static_cast<core::EResult>(out_jr.packet.proto_header.eresult())
        : core::EResult::OK;
    if (eresult != core::EResult::OK) {
        out_error = core::make_result_info(
            failure_error,
            static_cast<uint32_t>(eresult),
            RS_FAIL_REASON_UM_RESULT,
            0,
            detail_code);
        return false;
    }

    return true;
}

} // namespace

void ChatService::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    tracked_by_uuid_.clear();
    tracked_order_.clear();
    last_ordinal_by_peer_.clear();
}

bool ChatService::is_valid_utf8(std::string_view s) noexcept {
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        const uint8_t b0 = static_cast<uint8_t>(s[i]);
        if (b0 <= 0x7Fu) {
            ++i;
            continue;
        }
        if ((b0 & 0xE0u) == 0xC0u) {
            if (i + 1 >= n) return false;
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
            if ((b1 & 0xC0u) != 0x80u) return false;
            if (b0 < 0xC2u) return false; // overlong
            i += 2;
        } else if ((b0 & 0xF0u) == 0xE0u) {
            if (i + 2 >= n) return false;
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
            const uint8_t b2 = static_cast<uint8_t>(s[i + 2]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
            const uint32_t cp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12) |
                                (static_cast<uint32_t>(b1 & 0x3Fu) << 6) |
                                static_cast<uint32_t>(b2 & 0x3Fu);
            if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
            i += 3;
        } else if ((b0 & 0xF8u) == 0xF0u) {
            if (i + 3 >= n) return false;
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
            const uint8_t b2 = static_cast<uint8_t>(s[i + 2]);
            const uint8_t b3 = static_cast<uint8_t>(s[i + 3]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return false;
            const uint32_t cp = (static_cast<uint32_t>(b0 & 0x07u) << 18) |
                                (static_cast<uint32_t>(b1 & 0x3Fu) << 12) |
                                (static_cast<uint32_t>(b2 & 0x3Fu) << 6) |
                                static_cast<uint32_t>(b3 & 0x3Fu);
            if (cp < 0x10000u || cp > 0x10FFFFu) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

std::string ChatService::clip_utf8(std::string_view s, size_t max_bytes) {
    if (s.size() <= max_bytes) {
        return std::string(s);
    }
    size_t cut = max_bytes;
    while (cut > 0 && (static_cast<uint8_t>(s[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return std::string(s.substr(0, cut));
}

bool ChatService::is_valid_chat_text(std::string_view text) noexcept {
    if (text.empty() || text.size() > RS_MAX_CHAT_TEXT_BYTES) {
        return false;
    }
    bool all_ws = true;
    for (unsigned char ch : text) {
        if (ch == '\0') {
            return false;
        }
        if (std::isspace(ch) == 0) {
            all_ws = false;
        }
    }
    if (all_ws) {
        return false;
    }
    return is_valid_utf8(text);
}

bool ChatService::is_valid_message_uuid(std::string_view uuid) noexcept {
    std::array<uint8_t, 16> parsed{};
    return core::parse_uuid(uuid, parsed);
}

std::string ChatService::make_message_id(
    uint64_t peer_steam_id,
    uint64_t sender_steam_id,
    uint32_t timestamp_unix,
    uint32_t ordinal) {
    return std::to_string(peer_steam_id) + ":" +
           std::to_string(sender_steam_id) + ":" +
           std::to_string(timestamp_unix) + ":" +
           std::to_string(ordinal);
}

::CFriendMessages_GetRecentMessages_Request ChatService::build_recent_messages_request(
    uint64_t self_steam_id,
    uint64_t peer_steam_id) noexcept {
    CFriendMessages_GetRecentMessages_Request req;
    req.set_steamid1(self_steam_id);
    req.set_steamid2(peer_steam_id);
    req.set_count(static_cast<uint32_t>(kMaxRecentMessages));
    req.set_most_recent_conversation(true);
    req.set_bbcode_format(true);
    return req;
}

::CFriendMessages_SendMessage_Request ChatService::build_send_message_request(
    uint64_t peer_steam_id,
    std::string_view text) {
    // Ready UUID correlates local request/result; omit client_message_id on wire.
    CFriendMessages_SendMessage_Request req;
    req.set_steamid(peer_steam_id);
    req.set_chat_entry_type(kChatEntryTypeChatMsg);
    req.set_message(std::string(text));
    req.set_contains_bbcode(false);
    req.set_echo_to_sender(true);
    return req;
}

std::vector<ChatMessageRecord> ChatService::project_recent_messages(
    uint64_t self_steam_id,
    uint64_t peer_steam_id,
    const ::CFriendMessages_GetRecentMessages_Response& response) {
    std::vector<ChatMessageRecord> out;
    std::unordered_set<std::string> seen_ids;

    const uint32_t self_account = static_cast<uint32_t>(self_steam_id & 0xFFFFFFFFu);
    const uint32_t peer_account = static_cast<uint32_t>(peer_steam_id & 0xFFFFFFFFu);

    const int count = std::min<int>(response.messages_size(), static_cast<int>(kMaxRecentMessages));
    out.reserve(static_cast<size_t>(count));

    for (int i = 0; i < count; ++i) {
        const auto& m = response.messages(i);
        const uint32_t acct = m.accountid();
        if (acct == 0 || (acct != self_account && acct != peer_account)) {
            continue;
        }
        const uint64_t sender = individual_steam_id_from_account(acct);
        std::string msg_id = make_message_id(peer_steam_id, sender, m.timestamp(), m.ordinal());
        if (!seen_ids.insert(msg_id).second) {
            continue;
        }
        ChatMessageRecord rec;
        rec.friend_steam_id = peer_steam_id;
        rec.sender_steam_id = sender;
        rec.timestamp_unix = m.timestamp();
        rec.ordinal = m.ordinal();
        rec.state = RS_CHAT_STATE_SERVER_CONFIRMED;
        rec.outgoing = (sender == self_steam_id);
        rec.message_id = std::move(msg_id);
        rec.text = clip_utf8(m.message(), RS_MAX_CHAT_TEXT_BYTES);
        out.push_back(std::move(rec));
    }

    return out;
}

ChatMessageRecord ChatService::project_sent_message(
    uint64_t self_steam_id,
    uint64_t peer_steam_id,
    std::string_view original_text,
    std::string_view client_message_uuid,
    const ::CFriendMessages_SendMessage_Response& response) {
    std::string_view resolved_text = original_text;
    if (response.has_message_without_bb_code()) {
        resolved_text = response.message_without_bb_code();
    } else if (response.has_modified_message()) {
        resolved_text = response.modified_message();
    }

    ChatMessageRecord rec;
    rec.friend_steam_id = peer_steam_id;
    rec.sender_steam_id = self_steam_id;
    rec.timestamp_unix = response.server_timestamp();
    rec.ordinal = response.ordinal();
    rec.state = RS_CHAT_STATE_SERVER_CONFIRMED;
    rec.outgoing = true;
    rec.message_id = make_message_id(peer_steam_id, self_steam_id, rec.timestamp_unix, rec.ordinal);
    rec.client_message_uuid = std::string(client_message_uuid);
    rec.text = clip_utf8(resolved_text, RS_MAX_CHAT_TEXT_BYTES);
    return rec;
}

bool ChatService::project_incoming_notification(
    uint64_t self_steam_id,
    const ::CFriendMessages_IncomingMessage_Notification& notification,
    IncomingChatEvent& out_event) {
    out_event = {};
    const uint64_t peer = notification.steamid_friend();
    if (self_steam_id == 0 || peer == self_steam_id || !core::is_valid_individual_steam_id(peer)) {
        return false;
    }

    if (notification.chat_entry_type() == kChatEntryTypeTyping) {
        out_event.is_typing = true;
        out_event.friend_steam_id = peer;
        return true;
    }

    if (notification.chat_entry_type() != kChatEntryTypeChatMsg) {
        return false;
    }

    const bool local_echo = notification.local_echo();
    const uint64_t sender = local_echo ? self_steam_id : peer;
    // Steam's plain-text alternative can omit the URL of a chat attachment.
    const std::string_view formatted = notification.message();
    const bool attachment = formatted.find("[img") != std::string_view::npos ||
                            formatted.find("[IMG") != std::string_view::npos;
    const std::string_view raw_text = attachment || notification.message_no_bbcode().empty()
        ? formatted : std::string_view(notification.message_no_bbcode());

    out_event.is_typing = false;
    out_event.friend_steam_id = peer;
    out_event.message.friend_steam_id = peer;
    out_event.message.sender_steam_id = sender;
    out_event.message.timestamp_unix = notification.rtime32_server_timestamp();
    out_event.message.ordinal = notification.ordinal();
    out_event.message.state = RS_CHAT_STATE_SERVER_CONFIRMED;
    out_event.message.outgoing = local_echo;
    out_event.message.message_id = make_message_id(
        peer,
        sender,
        out_event.message.timestamp_unix,
        out_event.message.ordinal);
    out_event.message.text = clip_utf8(raw_text, RS_MAX_CHAT_TEXT_BYTES);
    return true;
}

bool ChatService::on_packet(
    uint64_t self_steam_id,
    const protocol::DecodedPacket& pkt,
    const FriendCheckFn& is_friend,
    IncomingChatEvent& out_event) {
    if (!pkt.is_proto) {
        return false;
    }
    if (pkt.emsg != protocol::EMsg::ServiceMethodSendToClient &&
        pkt.emsg != protocol::EMsg::ServiceMethod) {
        return false;
    }
    const std::string_view job_name = pkt.proto_header.target_job_name();
    if (job_name != "FriendMessagesClient.IncomingMessage#1" &&
        job_name != "FriendMessagesClient.IncomingMessage") {
        return false;
    }

    CFriendMessages_IncomingMessage_Notification notif;
    if (!notif.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
        return false;
    }

    const uint64_t peer = notif.steamid_friend();
    if (!core::is_valid_individual_steam_id(peer) || peer == self_steam_id) {
        return false;
    }
    if (!is_friend || !is_friend(peer)) {
        return false;
    }

    if (!project_incoming_notification(self_steam_id, notif, out_event)) {
        return false;
    }
    if (!out_event.is_typing) {
        record_ordinal(peer, out_event.message.ordinal);
    }
    return true;
}

ChatHistoryResult ChatService::get_recent_messages(
    networking::SteamCMClient& cm_client,
    uint64_t self_steam_id,
    uint64_t peer_steam_id,
    const FriendCheckFn& is_friend,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const RpcSender& custom_rpc) {
    ChatHistoryResult res;
    res.peer_steam_id = peer_steam_id;

    if (!core::is_valid_individual_steam_id(peer_steam_id) || peer_steam_id == self_steam_id) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_request");
        return res;
    }
    if (!is_friend || !is_friend(peer_steam_id)) {
        res.error = RS_ERR_NOT_A_FRIEND;
        res.result_info = core::make_result_info(RS_ERR_NOT_A_FRIEND, 0, RS_FAIL_REASON_NONE, 0, "not_a_friend");
        return res;
    }

    const auto req = build_recent_messages_request(self_steam_id, peer_steam_id);
    protocol::JobResult jr;
    rs_result_info_t err_info{};
    if (!execute_chat_rpc(
            cm_client,
            self_steam_id,
            "FriendMessages.GetRecentMessages#1",
            req,
            cancel_flag,
            timeout,
            custom_rpc,
            jr,
            err_info,
            RS_ERR_NETWORK,
            "chat_history_unavailable")) {
        res.error = err_info.error;
        res.result_info = err_info;
        return res;
    }

    CFriendMessages_GetRecentMessages_Response resp;
    if (!resp.ParseFromArray(jr.packet.body.data(), static_cast<int>(jr.packet.body.size()))) {
        if (logger_) {
            logger_->warn("ChatService", "Failed to parse GetRecentMessages response");
        }
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "chat_history_unavailable");
        return res;
    }

    res.messages = project_recent_messages(self_steam_id, peer_steam_id, resp);
    res.has_more = resp.more_available();
    for (const auto& m : res.messages) {
        record_ordinal(peer_steam_id, m.ordinal);
    }
    res.error = RS_OK;
    res.result_info = core::make_ok_result_info();
    return res;
}

ChatSendResult ChatService::send_message(
    networking::SteamCMClient& cm_client,
    uint64_t self_steam_id,
    uint64_t peer_steam_id,
    std::string_view message_uuid,
    std::string_view text,
    const FriendCheckFn& is_friend,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout,
    const RpcSender& custom_rpc) {
    ChatSendResult res;
    res.client_message_id = std::string(message_uuid);

    if (!core::is_valid_individual_steam_id(peer_steam_id) ||
        peer_steam_id == self_steam_id ||
        !is_valid_message_uuid(message_uuid) ||
        !is_valid_chat_text(text)) {
        res.error = RS_ERR_INVALID_ARG;
        res.result_info = core::make_result_info(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_request");
        return res;
    }
    if (!is_friend || !is_friend(peer_steam_id)) {
        res.error = RS_ERR_NOT_A_FRIEND;
        res.result_info = core::make_result_info(RS_ERR_NOT_A_FRIEND, 0, RS_FAIL_REASON_NONE, 0, "not_a_friend");
        return res;
    }

    TrackedChatMessage tracked;
    tracked.uuid = std::string(message_uuid);
    tracked.peer_steam_id = peer_steam_id;
    tracked.state = RS_CHAT_STATE_SENDING;
    track_uuid(tracked);

    const auto req = build_send_message_request(peer_steam_id, text);
    protocol::JobResult jr;
    rs_result_info_t err_info{};
    if (!execute_chat_rpc(
            cm_client,
            self_steam_id,
            "FriendMessages.SendMessage#1",
            req,
            cancel_flag,
            timeout,
            custom_rpc,
            jr,
            err_info,
            RS_ERR_CHAT_SEND_REJECTED,
            "chat_send_rejected")) {
        tracked.state = err_info.reason_enum == RS_FAIL_REASON_UM_RESULT ? RS_CHAT_STATE_FAILED : RS_CHAT_STATE_UNCONFIRMED;
        track_uuid(tracked);
        res.error = err_info.error;
        res.result_info = err_info;
        return res;
    }

    CFriendMessages_SendMessage_Response resp;
    if (!resp.ParseFromArray(jr.packet.body.data(), static_cast<int>(jr.packet.body.size())) ||
        !resp.has_server_timestamp() || resp.server_timestamp() == 0 || !resp.has_ordinal()) {
        tracked.state = RS_CHAT_STATE_UNCONFIRMED;
        track_uuid(tracked);
        res.error = RS_ERR_PROTOCOL;
        res.result_info = core::make_result_info(
            RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "chat_send_unconfirmed");
        return res;
    }

    res.message = project_sent_message(self_steam_id, peer_steam_id, text, message_uuid, resp);
    res.server_acknowledged = true;
    res.recipient_read = false;
    res.error = RS_OK;
    res.result_info = core::make_ok_result_info();

    tracked.timestamp_unix = res.message.timestamp_unix;
    tracked.ordinal = res.message.ordinal;
    tracked.state = RS_CHAT_STATE_SERVER_CONFIRMED;
    track_uuid(tracked);
    record_ordinal(peer_steam_id, res.message.ordinal);
    return res;
}

void ChatService::track_uuid(const TrackedChatMessage& entry) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tracked_by_uuid_.find(entry.uuid);
    if (it == tracked_by_uuid_.end()) {
        if (tracked_by_uuid_.size() >= kMaxTrackedMessages && !tracked_order_.empty()) {
            const std::string oldest = std::move(tracked_order_.front());
            tracked_order_.pop_front();
            tracked_by_uuid_.erase(oldest);
        }
        tracked_order_.push_back(entry.uuid);
    }
    tracked_by_uuid_[entry.uuid] = entry;
}

void ChatService::record_ordinal(uint64_t peer_steam_id, uint32_t ordinal) {
    if (ordinal == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto& current = last_ordinal_by_peer_[peer_steam_id];
    if (ordinal > current) {
        current = ordinal;
    }
}

std::optional<TrackedChatMessage> ChatService::lookup_tracked(std::string_view uuid) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tracked_by_uuid_.find(std::string(uuid));
    if (it == tracked_by_uuid_.end()) {
        return std::nullopt;
    }
    return it->second;
}

uint32_t ChatService::last_ordinal(uint64_t peer_steam_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = last_ordinal_by_peer_.find(peer_steam_id);
    if (it == last_ordinal_by_peer_.end()) {
        return 0;
    }
    return it->second;
}

} // namespace readysteam::social
