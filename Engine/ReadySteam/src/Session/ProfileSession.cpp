// SPDX-License-Identifier: GPL-3.0-only
#include "Session/ProfileSession.hpp"
#include "Authentication/PasswordAuth.hpp"
#include "Authentication/QRAuth.hpp"
#include "ContentProvider/DepotSelector.hpp"
#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"
#include "Licensing/OwnershipTicket.hpp"
#include "Protocol/KeyValue.hpp"

#include "steammessages_clientserver.pb.h"
#include "steammessages_clientserver_2.pb.h"
#include "steammessages_clientserver_friends.pb.h"
#include "steammessages_clientserver_login.pb.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>

namespace readysteam::session {

namespace {

constexpr uint64_t kUnassignedIndividualSteamId = 0x0110000100000000ULL;
constexpr std::array<int, 6> kReconnectBackoffSec = {1, 2, 4, 8, 16, 30};

char* dup_cstr(std::string_view s) {
    char* ptr = static_cast<char*>(std::malloc(s.size() + 1));
    if (!ptr) {
        return nullptr;
    }
    if (!s.empty()) {
        std::memcpy(ptr, s.data(), s.size());
    }
    ptr[s.size()] = '\0';
    return ptr;
}

const char* dup_optional_cstr(std::string_view s) {
    if (s.empty()) {
        return nullptr;
    }
    return dup_cstr(s);
}

bool serialize_proto(const google::protobuf::MessageLite& msg, std::vector<uint8_t>& out) {
    const size_t size = msg.ByteSizeLong();
    out.resize(size);
    if (size == 0) {
        return true;
    }
    return msg.SerializeToArray(out.data(), static_cast<int>(size));
}

bool is_alnum_guard_code(std::string_view code) noexcept {
    if (code.empty() || code.size() > 16) {
        return false;
    }
    for (unsigned char ch : code) {
        if (std::isalnum(ch) == 0) {
            return false;
        }
    }
    return true;
}

std::string make_random_uuid_str() {
    std::array<uint8_t, 16> bytes{};
    core::random_bytes(bytes);
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0Fu) | 0x40u);
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3Fu) | 0x80u);
    return core::format_uuid(bytes);
}

uint32_t generate_login_id() noexcept {
    std::array<uint8_t, 4> bytes{};
    core::random_bytes(bytes);
    const uint32_t raw =
        static_cast<uint32_t>(bytes[0]) |
        (static_cast<uint32_t>(bytes[1]) << 8) |
        (static_cast<uint32_t>(bytes[2]) << 16) |
        (static_cast<uint32_t>(bytes[3]) << 24);
    return (raw & 0x7FFFFFFFu) | 1u;
}

} // namespace

ProfileSession::ProfileSession(
    ProfileSessionConfig config,
    networking::CMDirectory* shared_directory,
    const core::Logger* logger,
    rs_event_callback_t on_event,
    void* event_user_data)
    : config_(std::move(config)),
      logger_(logger),
      http_client_(logger),
      cm_client_(logger, shared_directory),
      pics_(logger),
      pics_cache_(config_.cache_dir_path, library::PICSCache::kMaxEntriesLimit, logger),
      public_catalog_(&http_client_, logger),
      friends_(logger),
      social_confirmation_(logger),
      chat_service_(logger),
      rich_presence_(logger),
      game_invites_(logger),
      achievement_service_(logger),
      cloud_service_(logger),
      machine_id_(build_anonymized_machine_id()),
      default_login_id_(config_.login_id != 0 ? config_.login_id : generate_login_id()),
      on_event_(on_event),
      event_user_data_(event_user_data) {
    const uint32_t hb = std::clamp<uint32_t>(
        config_.heartbeat_interval_sec == 0 ? 15u : config_.heartbeat_interval_sec,
        10u,
        60u);
    config_.heartbeat_interval_sec = hb;
    cm_client_.set_heartbeat_interval(std::chrono::seconds(hb));
}

ProfileSession::~ProfileSession() {
    destroy();
}

void ProfileSession::initialize() {
    std::weak_ptr<ProfileSession> weak = weak_from_this();
    cm_client_.set_callbacks({
        [weak]() {
            if (auto self = weak.lock()) {
                self->handle_cm_connected();
            }
        },
        [weak](bool user_initiated) {
            if (auto self = weak.lock()) {
                self->handle_cm_disconnected(user_initiated);
            }
        },
        [weak](const protocol::DecodedPacket& pkt) {
            if (auto self = weak.lock()) {
                self->handle_cm_packet(pkt);
            }
        },
    });

    {
        std::lock_guard<std::mutex> lock(heartbeat_mutex_);
        heartbeat_stop_ = false;
        heartbeat_thread_ = std::thread(&ProfileSession::heartbeat_loop, this);
    }

#if defined(__APPLE__)
    power_observer_.start({
        [weak]() {
            if (auto self = weak.lock()) {
                self->handle_will_sleep();
            }
        },
        [weak]() {
            if (auto self = weak.lock()) {
                self->handle_did_wake();
            }
        },
    });
#endif
}

void ProfileSession::destroy() {
    if (destroying_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    session_epoch_.fetch_add(1, std::memory_order_acq_rel);

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        automatic_restart_suppressed_ = true;
        was_online_before_sleep_ = false;
        credentials_.refresh_token.clear();
        credentials_.username.clear();
        credentials_.guard_data.clear();
        credentials_.valid = false;
        token_state_.clear();
    }

#if defined(__APPLE__)
    power_observer_.stop();
#endif

    // Cancel pending guard challenge
    {
        std::lock_guard<std::mutex> lock(guard_mutex_);
        guard_sm_.cancel();
        guard_cv_.notify_all();
    }

    // Wake any logon waiter
    {
        std::lock_guard<std::mutex> lock(logon_mutex_);
        if (logon_waiting_) {
            logon_done_ = true;
            logon_eresult_ = core::EResult::Cancelled;
            logon_cv_.notify_all();
        }
    }

    // Cancel all active requests
    std::vector<std::shared_ptr<ActiveRequest>> to_cancel;
    {
        std::lock_guard<std::mutex> lock(requests_mutex_);
        to_cancel.reserve(active_requests_.size());
        for (auto& [id, req] : active_requests_) {
            to_cancel.push_back(req);
        }
    }
    for (auto& req : to_cancel) {
        req->cancel_flag.store(true, std::memory_order_release);
        if (req->on_cancel) {
            try {
                req->on_cancel();
            } catch (...) {
            }
        }
    }

    reset_session_services(false);

    // Stop reconnect thread
    {
        std::thread to_join;
        {
            std::lock_guard<std::mutex> lock(reconnect_mutex_);
            if (reconnect_cancel_) {
                reconnect_cancel_->store(true, std::memory_order_release);
            }
            reconnect_cv_.notify_all();
            if (reconnect_thread_.joinable()) {
                to_join = std::move(reconnect_thread_);
            }
        }
        if (to_join.joinable()) {
            if (to_join.get_id() == std::this_thread::get_id()) {
                to_join.detach();
            } else {
                to_join.join();
            }
        }
    }

    // Stop heartbeat thread
    {
        std::thread to_join;
        {
            std::lock_guard<std::mutex> lock(heartbeat_mutex_);
            heartbeat_stop_ = true;
            heartbeat_cv_.notify_all();
            if (heartbeat_thread_.joinable()) {
                to_join = std::move(heartbeat_thread_);
            }
        }
        if (to_join.joinable()) {
            if (to_join.get_id() == std::this_thread::get_id()) {
                to_join.detach();
            } else {
                to_join.join();
            }
        }
    }

    // Disconnect CM transport cleanly
    cm_client_.disconnect(true);
    cm_client_.set_callbacks({});

    // Drain workers (respecting re-entrancy guard if called inside a worker/callback)
    const auto self_tid = std::this_thread::get_id();
    std::vector<WorkerSlot> slots;
    {
        std::unique_lock<std::mutex> lock(worker_mutex_);
        const bool is_worker = active_worker_threads_.find(self_tid) != active_worker_threads_.end();
        const size_t target_workers = is_worker ? 1u : 0u;
        worker_cv_.wait(lock, [&]() {
            return active_workers_ <= target_workers;
        });
        slots = std::move(workers_);
        workers_.clear();
    }

    for (auto& slot : slots) {
        if (slot.thread.joinable()) {
            if (slot.thread.get_id() == self_tid) {
                slot.thread.detach();
            } else {
                slot.thread.join();
            }
        }
    }

    // Belt-and-suspenders: deliver RS_ERR_CANCELLED to any uncompleted request
    std::vector<std::shared_ptr<ActiveRequest>> leftovers;
    {
        std::lock_guard<std::mutex> lock(requests_mutex_);
        leftovers.reserve(active_requests_.size());
        for (auto& [id, req] : active_requests_) {
            leftovers.push_back(req);
        }
        active_requests_.clear();
    }
    for (auto& req : leftovers) {
        if (req->worker_owns_terminal) continue;
        if (!req->delivered.exchange(true, std::memory_order_acq_rel) && req->deliver_cancelled) {
            invoke_callback_guarded([&]() {
                req->deliver_cancelled(RS_ERR_CANCELLED);
            });
        }
    }

    // Wait for any in-flight event callbacks on other threads
    {
        std::unique_lock<std::mutex> lock(worker_mutex_);
        const auto callback = active_callback_threads_.find(self_tid);
        const size_t target_cbs = callback == active_callback_threads_.end() ? 0u : callback->second;
        worker_cv_.wait(lock, [&]() {
            return active_callbacks_ <= target_cbs;
        });
    }

    {
        std::lock_guard<std::mutex> lock(event_cb_mutex_);
        on_event_ = nullptr;
        event_user_data_ = nullptr;
    }
}

std::vector<uint8_t> ProfileSession::build_anonymized_machine_id() {
    auto random_sha1_hex = []() {
        std::array<uint8_t, 32> seed{};
        core::random_bytes(seed);
        std::array<uint8_t, 20> digest{};
        core::sha1(seed, digest);
        return core::hex_encode(digest, false);
    };

    protocol::KeyValue root("MessageObject");
    root.children.emplace_back("BB3", random_sha1_hex());
    root.children.emplace_back("FF2", random_sha1_hex());
    root.children.emplace_back("3B3", random_sha1_hex());

    std::vector<uint8_t> out;
    root.serialize_binary(out);
    return out;
}

rs_account_info_t ProfileSession::to_c_account(const social::SelfPersonaState& self) {
    rs_account_info_t info{};
    info.steam_id = self.steam_id;
    info.persona_state = self.persona_state;
    core::copy_bounded(info.account_name, self.account_name);
    core::copy_bounded(info.display_name, self.display_name);
    return info;
}

rs_friend_info_t ProfileSession::to_c_friend(const social::FriendRecord& rec) {
    rs_friend_info_t info{};
    info.steam_id = rec.steam_id;
    info.persona_state = rec.persona_state;
    info.relationship = rec.relationship;
    info.game_app_id = rec.game_app_id;
    core::copy_bounded(info.display_name, rec.display_name);
    core::copy_bounded(info.game_name, rec.game_name);
    core::copy_bounded(info.avatar_hash, rec.avatar_hash);
    return info;
}

void ProfileSession::invoke_callback_guarded(const std::function<void()>& fn) {
    if (!fn) {
        return;
    }
    const auto tid = std::this_thread::get_id();
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        ++active_callbacks_;
        ++active_callback_threads_[tid];
    }
    try {
        fn();
    } catch (...) {
    }
    {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        if (active_callbacks_ > 0) {
            --active_callbacks_;
        }
        const auto thread = active_callback_threads_.find(tid);
        if (thread != active_callback_threads_.end() && --thread->second == 0) {
            active_callback_threads_.erase(thread);
        }
        worker_cv_.notify_all();
    }
}

bool ProfileSession::spawn_worker(std::function<void()> task) {
    std::lock_guard<std::mutex> lock(worker_mutex_);
    if (destroying_.load(std::memory_order_acquire)) {
        return false;
    }

    // Reap already-finished worker threads.
    for (auto it = workers_.begin(); it != workers_.end();) {
        if (it->finished && it->finished->load(std::memory_order_acquire)) {
            if (it->thread.joinable()) {
                it->thread.join();
            }
            it = workers_.erase(it);
        } else {
            ++it;
        }
    }

    try {
        workers_.reserve(workers_.size() + 1);
        auto finished = std::make_shared<std::atomic<bool>>(false);
        auto self = shared_from_this();
        auto thread = std::thread([self, finished, fn = std::move(task)]() mutable {
            const auto tid = std::this_thread::get_id();
            {
                std::lock_guard<std::mutex> lk(self->worker_mutex_);
                self->active_worker_threads_.insert(tid);
            }
            try {
                fn();
            } catch (...) {
            }
            {
                std::lock_guard<std::mutex> lk(self->worker_mutex_);
                self->active_worker_threads_.erase(tid);
                if (self->active_workers_ > 0) {
                    --self->active_workers_;
                }
                // Once marked finished, this worker must not attempt to
                // reacquire worker_mutex_: a later spawn can join it there.
                finished->store(true, std::memory_order_release);
                self->worker_cv_.notify_all();
            }
        });
        ++active_workers_;
        workers_.push_back(WorkerSlot{std::move(thread), std::move(finished)});
    } catch (...) {
        return false;
    }
    return true;
}

std::shared_ptr<ActiveRequest> ProfileSession::create_request(
    std::function<void(rs_error_t)> deliver_cancelled) {
    auto req = std::make_shared<ActiveRequest>();
    req->id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
    if (req->id == RS_REQUEST_ID_INVALID) {
        req->id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
    }
    req->deliver_cancelled = std::move(deliver_cancelled);
    std::lock_guard<std::mutex> lock(requests_mutex_);
    active_requests_[req->id] = req;
    return req;
}

bool ProfileSession::claim_delivery(const std::shared_ptr<ActiveRequest>& req) {
    if (!req) {
        return false;
    }
    const bool won = !req->delivered.exchange(true, std::memory_order_acq_rel);
    erase_request(req->id);
    return won;
}

void ProfileSession::erase_request(rs_request_id_t id) {
    std::lock_guard<std::mutex> lock(requests_mutex_);
    active_requests_.erase(id);
}

void ProfileSession::emit_event(rs_event_t& ev) {
    if (destroying_.load(std::memory_order_acquire)) {
        return;
    }
    rs_event_callback_t cb = nullptr;
    void* ud = nullptr;
    {
        std::lock_guard<std::mutex> lock(event_cb_mutex_);
        cb = on_event_;
        ud = event_user_data_;
    }
    if (!cb) {
        return;
    }

    ev.header = RS_STRUCT_HEADER_INIT(rs_event_t);
    ev.sequence = event_sequence_.fetch_add(1, std::memory_order_relaxed) + 1;
    ev.session_epoch = session_epoch_.load(std::memory_order_acquire);
    if (ev.kind == RS_EVENT_HEARTBEAT) {
        ev.data.heartbeat.sequence = ev.sequence;
        ev.data.heartbeat.session_epoch = ev.session_epoch;
    }

    invoke_callback_guarded([&]() {
        cb(&ev, ud);
    });
}

void ProfileSession::emit_state_event(
    rs_connection_state_t state,
    rs_conn_result_context_t ctx,
    uint32_t steam_eresult,
    bool invalidate_credentials,
    double retry_after_sec,
    std::string_view reason) {
    rs_event_t ev{};
    ev.kind = RS_EVENT_STATE;
    ev.data.state.state = state;
    ev.data.state.result_context = ctx;
    ev.data.state.steam_eresult = steam_eresult;
    ev.data.state.invalidate_credentials = invalidate_credentials;
    ev.data.state.retry_after_sec = retry_after_sec;
    core::copy_bounded(ev.data.state.reason, reason);
    emit_event(ev);
}

void ProfileSession::emit_persona_event() {
    const auto self = friends_.self_persona();
    if (self.steam_id == 0) {
        return;
    }
    rs_event_t ev{};
    ev.kind = RS_EVENT_PERSONA;
    ev.data.persona.account = to_c_account(self);
    emit_event(ev);
}

void ProfileSession::emit_friends_event(
    bool incremental,
    const std::vector<social::FriendRecord>& friends) {
    std::vector<rs_friend_info_t> c_friends;
    c_friends.reserve(friends.size());
    for (const auto& f : friends) {
        c_friends.push_back(to_c_friend(f));
    }
    rs_event_t ev{};
    ev.kind = RS_EVENT_FRIENDS;
    ev.data.friends.changed = true;
    ev.data.friends.incremental = incremental;
    ev.data.friends.count = static_cast<uint32_t>(c_friends.size());
    ev.data.friends.friends = c_friends.empty() ? nullptr : c_friends.data();
    emit_event(ev);
}

void ProfileSession::emit_playing_session_event(bool blocked, uint32_t app_id) {
    rs_event_t ev{};
    ev.kind = RS_EVENT_PLAYING_SESSION;
    ev.data.playing_session.playing_session.playing_blocked = blocked;
    ev.data.playing_session.playing_session.playing_app_id = app_id;
    emit_event(ev);
}

void ProfileSession::emit_chat_message_event(const social::ChatMessageRecord& msg) {
    rs_event_t ev{};
    ev.kind = RS_EVENT_CHAT_MESSAGE;
    ev.data.chat_message.message.friend_steam_id = msg.friend_steam_id;
    ev.data.chat_message.message.sender_steam_id = msg.sender_steam_id;
    ev.data.chat_message.message.timestamp_unix = msg.timestamp_unix;
    ev.data.chat_message.message.ordinal = msg.ordinal;
    ev.data.chat_message.message.state = msg.state;
    ev.data.chat_message.message.outgoing = msg.outgoing;
    core::copy_bounded(ev.data.chat_message.message.message_id, msg.message_id);
    ev.data.chat_message.message.text = msg.text.c_str();
    emit_event(ev);
}

void ProfileSession::emit_chat_typing_event(uint64_t friend_steam_id) {
    rs_event_t ev{};
    ev.kind = RS_EVENT_CHAT_TYPING;
    ev.data.chat_typing.friend_steam_id = friend_steam_id;
    emit_event(ev);
}

void ProfileSession::emit_game_invite_event(const social::GameInviteRecord& invite) {
    rs_event_t ev{};
    ev.kind = RS_EVENT_GAME_INVITE;
    ev.data.game_invite.invite = invite.to_c_struct();
    emit_event(ev);
}

void ProfileSession::emit_rich_presence_event(const social::RichPresenceEntry& entry) {
    std::vector<rs_rich_presence_kv_t> kvs;
    kvs.reserve(entry.kvs.size());
    for (const auto& [k, v] : entry.kvs) {
        kvs.push_back(rs_rich_presence_kv_t{k.c_str(), v.c_str()});
    }
    rs_event_t ev{};
    ev.kind = RS_EVENT_RICH_PRESENCE;
    ev.data.rich_presence.entry.friend_steam_id = entry.friend_steam_id;
    ev.data.rich_presence.entry.app_id = entry.app_id;
    ev.data.rich_presence.entry.kv_count = static_cast<uint32_t>(kvs.size());
    ev.data.rich_presence.entry.kvs = kvs.empty() ? nullptr : kvs.data();
    emit_event(ev);
}

void ProfileSession::reset_session_services(bool clear_persistent_caches) {
    pics_.reset();
    license_list_.reset();
    friends_.reset();
    social_confirmation_.reset();
    chat_service_.reset();
    rich_presence_.reset();
    game_invites_.reset();
    achievement_service_.reset();
    entitlement_cache_.invalidate();
    {
        std::lock_guard<std::mutex> lock(guard_mutex_);
        guard_sm_.reset();
    }
    if (clear_persistent_caches) {
        pics_cache_.clear();
        public_catalog_.clear_cache();
    }
}

bool ProfileSession::is_confirmed_friend(uint64_t steam_id) const {
    if (!core::is_valid_individual_steam_id(steam_id)) {
        return false;
    }
    const auto list = friends_.snapshot_friends();
    for (const auto& f : list) {
        if (f.steam_id == steam_id && f.relationship == RS_FRIEND_REL_FRIEND) {
            return true;
        }
    }
    return false;
}

rs_error_t ProfileSession::require_online_epoch(uint64_t& out_epoch, uint64_t& out_steam_id) const {
    if (destroying_.load(std::memory_order_acquire)) {
        return RS_ERR_NOT_INITIALIZED;
    }
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (state_ != RS_CONN_ONLINE) {
            return RS_ERR_NOT_ONLINE;
        }
        out_epoch = session_epoch_.load(std::memory_order_acquire);
    }
    out_steam_id = cm_client_.steam_id();
    if (!cm_client_.is_connected() || !core::is_valid_individual_steam_id(out_steam_id)) {
        return RS_ERR_NOT_ONLINE;
    }
    return RS_OK;
}

bool ProfileSession::is_current_online_epoch(uint64_t epoch, uint64_t steam_id) const noexcept {
    return !destroying_.load(std::memory_order_acquire) && current_epoch() == epoch &&
           cm_client_.is_connected() && cm_client_.steam_id() == steam_id;
}

void ProfileSession::set_state_locked(rs_connection_state_t next_state, std::string_view reason) {
    state_ = next_state;
    reason_.assign(reason);
}

void ProfileSession::handle_cm_connected() {
    if (logger_) {
        logger_->info("ProfileSession", "Steam CM WebSocket connected");
    }
}

void ProfileSession::handle_cm_disconnected(bool user_initiated) {
    // Wake any pending logon waiter immediately
    {
        std::lock_guard<std::mutex> lock(logon_mutex_);
        if (logon_waiting_) {
            logon_done_ = true;
            logon_eresult_ = core::EResult::NoConnection;
            logon_cv_.notify_all();
        }
    }

    pics_.reset();
    license_list_.reset();
    social_confirmation_.reset();
    entitlement_cache_.invalidate();

    if (destroying_.load(std::memory_order_acquire) || user_initiated) {
        return;
    }

    bool should_reconnect = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!automatic_restart_suppressed_ && credentials_.valid &&
            state_ != RS_CONN_AUTHORIZATION_REQUIRED &&
            state_ != RS_CONN_LOGGED_OUT) {
            session_epoch_.fetch_add(1, std::memory_order_acq_rel);
            set_state_locked(RS_CONN_RECONNECTING, "network_disconnected");
            result_context_ = RS_CONN_CTX_TRANSPORT_CLEANUP;
            retry_after_sec_ = 0.0;
            should_reconnect = true;
            start_reconnect_locked(false);
        }
    }

    if (should_reconnect) {
        emit_state_event(
            RS_CONN_RECONNECTING,
            RS_CONN_CTX_TRANSPORT_CLEANUP,
            0,
            false,
            0.0,
            "network_disconnected");
    }
}

void ProfileSession::handle_cm_packet(const protocol::DecodedPacket& pkt) {
    if (destroying_.load(std::memory_order_acquire)) {
        return;
    }

    switch (pkt.emsg) {
        case protocol::EMsg::ClientLogOnResponse: {
            core::EResult er = core::EResult::Fail;
            if (pkt.is_proto) {
                CMsgClientLogonResponse resp;
                if (resp.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
                    er = static_cast<core::EResult>(resp.eresult());
                }
            }
            std::lock_guard<std::mutex> lock(logon_mutex_);
            if (logon_waiting_) {
                logon_eresult_ = er;
                logon_done_ = true;
                logon_cv_.notify_all();
            }
            break;
        }

        case protocol::EMsg::ClientLoggedOff: {
            core::EResult er = core::EResult::Fail;
            if (pkt.is_proto) {
                CMsgClientLoggedOff msg;
                if (msg.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
                    er = static_cast<core::EResult>(msg.eresult());
                }
            }
            apply_logoff(er, false);
            break;
        }

        case protocol::EMsg::ClientPlayingSessionState: {
            if (!pkt.is_proto) {
                break;
            }
            CMsgClientPlayingSessionState msg;
            if (!msg.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
                break;
            }
            bool online = false;
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                has_playing_session_ = true;
                playing_blocked_ = msg.playing_blocked();
                playing_app_id_ = msg.playing_app();
                online = (state_ == RS_CONN_ONLINE);
            }
            if (online) {
                emit_playing_session_event(msg.playing_blocked(), msg.playing_app());
            }
            break;
        }

        case protocol::EMsg::ClientAccountInfo: {
            if (!pkt.is_proto) {
                break;
            }
            CMsgClientAccountInfo msg;
            if (!msg.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
                break;
            }
            if (msg.has_persona_name()) {
                friends_.set_self_display_name(msg.persona_name());
                bool online = false;
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    online = (state_ == RS_CONN_ONLINE);
                }
                if (online) {
                    emit_persona_event();
                }
            }
            break;
        }

        case protocol::EMsg::ClientFriendsList: {
            bool incremental = false;
            std::vector<social::FriendRecord> updated;
            if (friends_.on_friends_list(pkt, cm_client_, incremental, updated)) {
                bool online = false;
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    online = (state_ == RS_CONN_ONLINE);
                }
                if (online) {
                    emit_friends_event(incremental, updated);
                }
            }
            social_confirmation_.on_packet(pkt, cm_client_.steam_id());
            break;
        }

        case protocol::EMsg::ClientPersonaState: {
            std::vector<social::FriendRecord> updated_friends;
            const auto [self_upd, friends_upd] = friends_.on_persona_state(pkt, updated_friends);
            bool online = false;
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                online = (state_ == RS_CONN_ONLINE);
            }
            if (online) {
                if (self_upd) {
                    emit_persona_event();
                }
                if (friends_upd && !updated_friends.empty()) {
                    emit_friends_event(true, updated_friends);
                }
            }
            break;
        }

        case protocol::EMsg::ClientPersonaChangeResponse: {
            const uint64_t self_id = cm_client_.steam_id();
            social_confirmation_.on_packet(pkt, self_id);
            if (pkt.is_proto) {
                CMsgPersonaChangeResponse msg;
                if (msg.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size())) &&
                    msg.result() == static_cast<uint32_t>(core::EResult::OK) &&
                    !msg.player_name().empty()) {
                    friends_.set_self_display_name(msg.player_name());
                    bool online = false;
                    {
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        online = (state_ == RS_CONN_ONLINE);
                    }
                    if (online) {
                        emit_persona_event();
                    }
                }
            }
            break;
        }

        case protocol::EMsg::ClientAddFriendResponse:
            social_confirmation_.on_packet(pkt, cm_client_.steam_id());
            break;

        case protocol::EMsg::ServiceMethodSendToClient:
        case protocol::EMsg::ServiceMethod: {
            const uint64_t self_id = cm_client_.steam_id();
            social::IncomingChatEvent chat_ev;
            if (chat_service_.on_packet(
                    self_id,
                    pkt,
                    [this](uint64_t sid) { return is_confirmed_friend(sid); },
                    chat_ev)) {
                bool online = false;
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    online = (state_ == RS_CONN_ONLINE);
                }
                if (online) {
                    if (chat_ev.is_typing) {
                        emit_chat_typing_event(chat_ev.friend_steam_id);
                    } else {
                        emit_chat_message_event(chat_ev.message);
                    }
                }
            }
            break;
        }

        case protocol::EMsg::ClientRichPresenceInfo: {
            const uint64_t self_id = cm_client_.steam_id();
            auto entries = rich_presence_.on_packet(
                self_id,
                pkt,
                [this](uint64_t sid) { return is_confirmed_friend(sid); });
            if (!entries.empty()) {
                bool online = false;
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    online = (state_ == RS_CONN_ONLINE);
                }
                if (online) {
                    for (const auto& entry : entries) {
                        emit_rich_presence_event(entry);
                    }
                }
            }
            break;
        }

        case protocol::EMsg::ClientInviteToGame:
        case protocol::EMsg::ClientMMSInviteToLobby: {
            const uint64_t self_id = cm_client_.steam_id();
            social::GameInviteRecord invite;
            if (game_invites_.on_packet(
                    self_id,
                    pkt,
                    [this](uint64_t sid) { return is_confirmed_friend(sid); },
                    invite)) {
                bool online = false;
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    online = (state_ == RS_CONN_ONLINE);
                }
                if (online) {
                    emit_game_invite_event(invite);
                }
            }
            break;
        }

        case protocol::EMsg::ClientLicenseList:
            license_list_.on_packet(pkt);
            break;

        case protocol::EMsg::ClientPICSProductInfoResponse:
            pics_.on_product_info_response(pkt);
            break;

        default:
            break;
    }
}

void ProfileSession::apply_logoff(core::EResult eresult, bool rejected_logon) {
    rs_connection_state_t next_state = RS_CONN_LOGGED_OUT;
    std::string why;
    bool invalidate = false;

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (destroying_.load(std::memory_order_acquire)) {
            return;
        }
        automatic_restart_suppressed_ = true;
        was_online_before_sleep_ = false;
        session_epoch_.fetch_add(1, std::memory_order_acq_rel);

        invalidate = rejected_logon && core::eresult_invalidates_credentials(eresult);
        const bool needs_auth = invalidate ||
            eresult == core::EResult::AccountDisabled ||
            eresult == core::EResult::AccountLockedDown;
        if (invalidate) {
            credentials_.refresh_token.clear();
            credentials_.username.clear();
            credentials_.guard_data.clear();
            credentials_.valid = false;
            token_state_.mark_revoked();
        }
        next_state = needs_auth ? RS_CONN_AUTHORIZATION_REQUIRED : RS_CONN_LOGGED_OUT;
        why = core::logoff_reason_code(eresult, rejected_logon);
        if (!invalidate && auth::TokenLifecycle::is_revoked_or_invalid_grant(eresult, why)) {
            token_state_.mark_revoked();
        }

        last_steam_eresult_ = static_cast<uint32_t>(eresult);
        result_context_ = rejected_logon ? RS_CONN_CTX_LOGON_RESPONSE : RS_CONN_CTX_LOGGED_OFF;
        retry_after_sec_ = 0.0;
        set_state_locked(next_state, why);

        if (reconnect_cancel_) {
            reconnect_cancel_->store(true, std::memory_order_release);
            reconnect_cv_.notify_all();
        }
    }

    emit_state_event(
        next_state,
        rejected_logon ? RS_CONN_CTX_LOGON_RESPONSE : RS_CONN_CTX_LOGGED_OFF,
        static_cast<uint32_t>(eresult),
        invalidate,
        0.0,
        why);

    if (!rejected_logon) {
        auto self = shared_from_this();
        const uint64_t stopped_epoch = session_epoch_.load(std::memory_order_acquire);
        spawn_worker([self, stopped_epoch, invalidate]() {
            std::lock_guard<std::mutex> life(self->lifecycle_mutex_);
            if (self->session_epoch_.load(std::memory_order_acquire) != stopped_epoch) {
                return;
            }
            self->cm_client_.disconnect(true);
            self->reset_session_services(invalidate);
        });
    }
}

ProfileSession::LogonOutcome ProfileSession::perform_cm_logon(
    const std::string& username,
    const core::SecretBuffer& refresh_token,
    uint32_t login_id,
    std::atomic<bool>& cancel_flag,
    std::chrono::milliseconds timeout) {
    LogonOutcome outcome;
    if (cancel_flag.load(std::memory_order_acquire)) {
        outcome.error = RS_ERR_CANCELLED;
        outcome.detail_code = "cancelled";
        return outcome;
    }
    if (!cm_client_.is_connected()) {
        outcome.error = RS_ERR_DISCONNECTED;
        outcome.detail_code = "disconnected";
        return outcome;
    }

    const uint32_t effective_login_id = (login_id != 0) ? login_id : default_login_id_;

    CMsgClientLogon logon;
    logon.set_protocol_version(protocol::kCurrentProtocolVersion);
    logon.mutable_obfuscated_private_ip()->set_v4(effective_login_id);
    logon.set_deprecated_obfustucated_private_ip(effective_login_id);
    logon.set_account_name(username);
    logon.set_access_token(std::string(refresh_token.as_string_view()));
    logon.set_should_remember_password(true);
    logon.set_client_os_type(static_cast<uint32_t>(auth::default_client_os_type()));
    logon.set_client_language("english");
    logon.set_client_package_version(1771);
    logon.set_supports_rate_limit_response(true);
    logon.set_chat_mode(2u);
    if (!machine_id_.empty()) {
        logon.set_machine_id(machine_id_.data(), static_cast<int>(machine_id_.size()));
    }

    std::vector<uint8_t> body;
    if (!serialize_proto(logon, body)) {
        outcome.error = RS_ERR_INTERNAL;
        outcome.detail_code = "serialize_failed";
        return outcome;
    }

    {
        std::lock_guard<std::mutex> lock(logon_mutex_);
        logon_waiting_ = true;
        logon_done_ = false;
        logon_eresult_ = core::EResult::Invalid;
    }

    ::CMsgProtoBufHeader hdr;
    hdr.set_steamid(kUnassignedIndividualSteamId);
    hdr.set_client_sessionid(0);

    if (!cm_client_.send_proto(protocol::EMsg::ClientLogon, std::move(hdr), body)) {
        std::lock_guard<std::mutex> lock(logon_mutex_);
        logon_waiting_ = false;
        outcome.error = RS_ERR_DISCONNECTED;
        outcome.detail_code = "logon_send_failed";
        return outcome;
    }

    const auto deadline = std::chrono::steady_clock::now() +
        (timeout.count() > 0 ? timeout : std::chrono::seconds(20));

    core::EResult er = core::EResult::Invalid;
    {
        std::unique_lock<std::mutex> lock(logon_mutex_);
        while (!logon_done_) {
            if (cancel_flag.load(std::memory_order_acquire) ||
                destroying_.load(std::memory_order_acquire)) {
                logon_waiting_ = false;
                outcome.error = RS_ERR_CANCELLED;
                outcome.detail_code = "cancelled";
                return outcome;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                logon_waiting_ = false;
                outcome.error = RS_ERR_TIMEOUT;
                outcome.steam_eresult = core::EResult::Timeout;
                outcome.detail_code = "logon_timeout";
                return outcome;
            }
            const auto step = std::min<std::chrono::milliseconds>(
                std::chrono::milliseconds(50),
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now));
            logon_cv_.wait_for(lock, step);
        }
        er = logon_eresult_;
        logon_waiting_ = false;
    }

    outcome.steam_eresult = er;
    if (er == core::EResult::OK) {
        outcome.error = RS_OK;
        return outcome;
    }

    outcome.error = core::map_eresult_to_rs_error(er);
    outcome.detail_code = "steam_login_failed";
    return outcome;
}

bool ProfileSession::send_persona_status(rs_persona_state_t state) {
    if (!cm_client_.is_connected()) {
        return false;
    }
    CMsgClientChangeStatus msg;
    msg.set_persona_state(state);
    std::vector<uint8_t> body;
    if (!serialize_proto(msg, body)) {
        return false;
    }
    ::CMsgProtoBufHeader hdr;
    if (!cm_client_.send_proto(protocol::EMsg::ClientChangeStatus, std::move(hdr), body)) return false;
    friends_.set_self_persona_state(state);
    return true;
}

void ProfileSession::stop_reconnect_locked() {
    if (reconnect_cancel_) {
        reconnect_cancel_->store(true, std::memory_order_release);
    }
    reconnect_cv_.notify_all();
}

void ProfileSession::start_reconnect_locked(bool immediate_first) {
    std::thread old_thread;
    {
        std::lock_guard<std::mutex> lock(reconnect_mutex_);
        if (reconnect_cancel_) {
            reconnect_cancel_->store(true, std::memory_order_release);
        }
        reconnect_cv_.notify_all();
        if (reconnect_thread_.joinable()) {
            old_thread = std::move(reconnect_thread_);
        }
        if (destroying_.load(std::memory_order_acquire)) {
            return;
        }
        auto next_cancel = std::make_shared<std::atomic<bool>>(false);
        reconnect_cancel_ = next_cancel;
        const uint64_t expected_epoch = session_epoch_.load(std::memory_order_acquire);
        auto self = shared_from_this();
        reconnect_thread_ = std::thread([self, expected_epoch, next_cancel, immediate_first]() {
            self->reconnect_loop(expected_epoch, std::move(next_cancel), immediate_first);
        });
    }
    if (old_thread.joinable()) {
        if (old_thread.get_id() == std::this_thread::get_id()) {
            old_thread.detach();
        } else {
            old_thread.join();
        }
    }
}

void ProfileSession::reconnect_loop(
    uint64_t expected_epoch,
    std::shared_ptr<std::atomic<bool>> cancel_token,
    bool immediate_first) {
    std::array<int, 7> schedule{};
    size_t count = 0;
    if (immediate_first) {
        schedule[count++] = 0;
    }
    for (int sec : kReconnectBackoffSec) {
        schedule[count++] = sec;
    }

    for (size_t idx = 0; idx < count; ++idx) {
        const int delay_sec = schedule[idx];

        std::string username;
        core::SecretBuffer token;
        uint32_t login_id = 0;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (destroying_.load(std::memory_order_acquire) ||
                cancel_token->load(std::memory_order_acquire) ||
                automatic_restart_suppressed_ ||
                session_epoch_.load(std::memory_order_acquire) != expected_epoch ||
                !credentials_.valid) {
                return;
            }
            username = credentials_.username;
            token = credentials_.refresh_token;
            login_id = default_login_id_;
            retry_after_sec_ = static_cast<double>(delay_sec);
            set_state_locked(RS_CONN_RECONNECTING, "network_disconnected");
        }

        if (delay_sec > 0) {
            emit_state_event(
                RS_CONN_RECONNECTING,
                RS_CONN_CTX_NONE,
                0,
                false,
                static_cast<double>(delay_sec),
                "network_disconnected");

            std::unique_lock<std::mutex> lock(reconnect_mutex_);
            const auto wake_at = std::chrono::steady_clock::now() + std::chrono::seconds(delay_sec);
            reconnect_cv_.wait_until(lock, wake_at, [&]() {
                return destroying_.load(std::memory_order_acquire) ||
                       cancel_token->load(std::memory_order_acquire) ||
                       session_epoch_.load(std::memory_order_acquire) != expected_epoch;
            });
        }

        if (destroying_.load(std::memory_order_acquire) ||
            cancel_token->load(std::memory_order_acquire) ||
            session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            return;
        }

        std::lock_guard<std::mutex> life(lifecycle_mutex_);
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (destroying_.load(std::memory_order_acquire) ||
                cancel_token->load(std::memory_order_acquire) ||
                automatic_restart_suppressed_ ||
                session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
                return;
            }
            result_context_ = RS_CONN_CTX_TRANSPORT_CLEANUP;
        }

        cm_client_.disconnect(true);
        reset_session_services(false);

        if (cancel_token->load(std::memory_order_acquire) ||
            session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            return;
        }

        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            result_context_ = RS_CONN_CTX_TRANSPORT_CONNECT;
        }

        if (!cm_client_.connect(std::chrono::seconds(15))) {
            continue;
        }

        if (cancel_token->load(std::memory_order_acquire) ||
            session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            cm_client_.disconnect(true);
            return;
        }

        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            result_context_ = RS_CONN_CTX_LOGON_START;
        }

        const auto logon = perform_cm_logon(
            username, token, login_id, *cancel_token, std::chrono::seconds(15));

        if (cancel_token->load(std::memory_order_acquire) ||
            session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            cm_client_.disconnect(true);
            return;
        }

        if (logon.error == RS_OK) {
            const uint64_t sid = cm_client_.steam_id();
            friends_.set_self(sid, username);
            send_persona_status(RS_PERSONA_ONLINE);
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                last_steam_eresult_ = static_cast<uint32_t>(core::EResult::OK);
                result_context_ = RS_CONN_CTX_LOGON_RESPONSE;
                retry_after_sec_ = 0.0;
                has_playing_session_ = false;
                set_state_locked(RS_CONN_ONLINE, "reconnected");
            }
            emit_state_event(
                RS_CONN_ONLINE,
                RS_CONN_CTX_LOGON_RESPONSE,
                static_cast<uint32_t>(core::EResult::OK),
                false,
                0.0,
                "reconnected");
            emit_persona_event();
            return;
        }

        if (core::eresult_invalidates_credentials(logon.steam_eresult) ||
            core::eresult_is_remote_kick(logon.steam_eresult) ||
            logon.steam_eresult == core::EResult::AccessDenied) {
            apply_logoff(logon.steam_eresult, true);
            cm_client_.disconnect(true);
            return;
        }
    }

    // Backoff exhausted
    bool emit_exhausted = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!destroying_.load(std::memory_order_acquire) &&
            !cancel_token->load(std::memory_order_acquire) &&
            !automatic_restart_suppressed_ &&
            session_epoch_.load(std::memory_order_acquire) == expected_epoch) {
            automatic_restart_suppressed_ = true;
            session_epoch_.fetch_add(1, std::memory_order_acq_rel);
            retry_after_sec_ = 0.0;
            set_state_locked(RS_CONN_OFFLINE, "reconnect_exhausted");
            emit_exhausted = true;
        }
    }
    if (emit_exhausted) {
        emit_state_event(
            RS_CONN_OFFLINE,
            RS_CONN_CTX_NONE,
            0,
            false,
            0.0,
            "reconnect_exhausted");
        std::lock_guard<std::mutex> life(lifecycle_mutex_);
        cm_client_.disconnect(true);
    }
}

void ProfileSession::heartbeat_loop() {
    const auto interval = std::chrono::seconds(config_.heartbeat_interval_sec);
    while (true) {
        {
            std::unique_lock<std::mutex> lock(heartbeat_mutex_);
            heartbeat_cv_.wait_for(lock, interval, [this]() {
                return heartbeat_stop_ || destroying_.load(std::memory_order_acquire);
            });
            if (heartbeat_stop_ || destroying_.load(std::memory_order_acquire)) {
                break;
            }
        }
        rs_connection_state_t st = RS_CONN_OFFLINE;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            st = state_;
        }
        if (st == RS_CONN_ONLINE) {
            rs_event_t ev{};
            ev.kind = RS_EVENT_HEARTBEAT;
            ev.data.heartbeat.state = st;
            emit_event(ev);
            // Fill heartbeat payload seq/epoch after emit_event sets outer fields?
            // Note: Swift reads `h.sequence != 0 ? h.sequence : seq`, so outer seq/epoch works cleanly.
        }
    }
}

#if defined(__APPLE__)
void ProfileSession::handle_will_sleep() {
    if (destroying_.load(std::memory_order_acquire)) {
        return;
    }
    bool should_pause = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if ((state_ == RS_CONN_ONLINE ||
             state_ == RS_CONN_RECONNECTING ||
             state_ == RS_CONN_CONNECTING) &&
            credentials_.valid && !automatic_restart_suppressed_) {
            was_online_before_sleep_ = true;
            session_epoch_.fetch_add(1, std::memory_order_acq_rel);
            set_state_locked(RS_CONN_RECONNECTING, "system_sleep");
            result_context_ = RS_CONN_CTX_TRANSPORT_CLEANUP;
            should_pause = true;
            stop_reconnect_locked();
        }
    }
    if (should_pause) {
        if (logger_) {
            logger_->info("ProfileSession", "System sleep detected; pausing CM connection");
        }
        cm_client_.disconnect(true);
        emit_state_event(
            RS_CONN_RECONNECTING,
            RS_CONN_CTX_TRANSPORT_CLEANUP,
            0,
            false,
            0.0,
            "system_sleep");
    }
}

void ProfileSession::handle_did_wake() {
    if (destroying_.load(std::memory_order_acquire)) {
        return;
    }
    bool should_wake_reconnect = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (was_online_before_sleep_ && !automatic_restart_suppressed_ && credentials_.valid) {
            was_online_before_sleep_ = false;
            session_epoch_.fetch_add(1, std::memory_order_acq_rel);
            set_state_locked(RS_CONN_RECONNECTING, "system_wake");
            start_reconnect_locked(true);
            should_wake_reconnect = true;
        }
    }
    if (should_wake_reconnect && logger_) {
        logger_->info("ProfileSession", "System wake detected; initiating bounded reconnect");
    }
}
#endif

rs_error_t ProfileSession::begin_qr_auth(
    const std::string& device_friendly_name,
    bool persistent_session,
    rs_request_id_t* out_req_id,
    rs_auth_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;
    if (destroying_.load(std::memory_order_acquire)) {
        return RS_ERR_NOT_INITIALIZED;
    }

    auto deliver_err = [cb, ctx](rs_request_id_t id, rs_error_t err, uint32_t eresult, std::string_view detail) {
        const rs_result_info_t info = core::make_result_info(err, eresult, RS_FAIL_REASON_NONE, 0, detail);
        cb(id, &info, nullptr, ctx);
    };

    auto req = create_request([cb, ctx](rs_error_t err) {
        // Note: req->id captured below via weak/shared when needed; placeholder overridden after creation.
        (void)err;
        (void)cb;
        (void)ctx;
    });
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, deliver_err](rs_error_t err) {
        deliver_err(req_id, err, 0, "cancelled");
    };
    req->on_cancel = [this, req]() {
        std::lock_guard<std::mutex> lock(logon_mutex_);
        logon_cv_.notify_all();
    };

    auto self = shared_from_this();
    const std::string friendly = device_friendly_name.empty()
        ? config_.device_friendly_name
        : device_friendly_name;
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? std::max<uint32_t>(config_.request_timeout_sec, 120u) : 120u);

    const bool spawned = spawn_worker([self, req, req_id, friendly, persistent_session, timeout, cb, ctx, deliver_err]() {
        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { deliver_err(req_id, RS_ERR_CANCELLED, 0, "cancelled"); });
            }
            return;
        }

        std::unique_lock<std::mutex> life(self->lifecycle_mutex_, std::try_to_lock);
        if (!life.owns_lock()) {
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { deliver_err(req_id, RS_ERR_BUSY, 0, "busy"); });
            }
            return;
        }

        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            if (self->state_ == RS_CONN_ONLINE) {
                life.unlock();
                const auto account = self->to_c_account(self->friends_.self_persona());
                if (self->claim_delivery(req)) {
                    const rs_result_info_t ok = core::make_ok_result_info();
                    self->invoke_callback_guarded([&]() { cb(req_id, &ok, &account, ctx); });
                }
                return;
            }
            self->automatic_restart_suppressed_ = true;
            self->stop_reconnect_locked();
            self->session_epoch_.fetch_add(1, std::memory_order_acq_rel);
            self->result_context_ = RS_CONN_CTX_TRANSPORT_CLEANUP;
            self->last_steam_eresult_ = 0;
        }

        const uint64_t expected_epoch = self->session_epoch_.load(std::memory_order_acquire);

        self->cm_client_.disconnect(true);
        self->reset_session_services(false);

        if (req->cancel_flag.load(std::memory_order_acquire) ||
            self->session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { deliver_err(req_id, RS_ERR_CANCELLED, 0, "cancelled"); });
            }
            return;
        }

        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            self->result_context_ = RS_CONN_CTX_TRANSPORT_CONNECT;
            self->set_state_locked(RS_CONN_CONNECTING, "explicit_connect");
        }
        self->emit_state_event(
            RS_CONN_CONNECTING, RS_CONN_CTX_TRANSPORT_CONNECT, 0, false, 0.0, "explicit_connect");

        if (!self->cm_client_.connect(std::chrono::seconds(10))) {
            const bool cancelled = req->cancel_flag.load(std::memory_order_acquire);
            {
                std::lock_guard<std::mutex> slock(self->state_mutex_);
                if (self->session_epoch_.load(std::memory_order_acquire) == expected_epoch) {
                    self->set_state_locked(RS_CONN_OFFLINE, "connect_failed");
                }
            }
            self->emit_state_event(RS_CONN_OFFLINE, RS_CONN_CTX_TRANSPORT_CONNECT, 0, false, 0.0, "connect_failed");
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() {
                    deliver_err(req_id, cancelled ? RS_ERR_CANCELLED : RS_ERR_NETWORK, 0, "connect_failed");
                });
            }
            return;
        }

        if (req->cancel_flag.load(std::memory_order_acquire) ||
            self->session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            self->cm_client_.disconnect(true);
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { deliver_err(req_id, RS_ERR_CANCELLED, 0, "cancelled"); });
            }
            return;
        }

        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            self->set_state_locked(RS_CONN_AUTHENTICATING, "explicit_authentication");
        }
        self->emit_state_event(
            RS_CONN_AUTHENTICATING, RS_CONN_CTX_NONE, 0, false, 0.0, "explicit_authentication");

        auth::QRAuthRequest qr_req;
        qr_req.device_friendly_name = friendly;
        qr_req.persistent_session = persistent_session;
        qr_req.timeout = timeout;

        auto auth_res = auth::QRAuth::authenticate(
            self->cm_client_,
            self->logger_,
            qr_req,
            [self, req_id, &req](const std::string& url) {
                if (req->cancel_flag.load(std::memory_order_acquire)) {
                    return;
                }
                rs_event_t ev{};
                ev.kind = RS_EVENT_QR_CHALLENGE;
                ev.data.qr_challenge.request_id = req_id;
                ev.data.qr_challenge.url = url.c_str();
                self->emit_event(ev);
            },
            req->cancel_flag,
            [self, req_id, &req, expected_epoch]() {
                if (req->cancel_flag.load(std::memory_order_acquire) ||
                    self->session_epoch_.load(std::memory_order_acquire) != expected_epoch) return;
                rs_event_t ev{};
                ev.kind = RS_EVENT_GUARD_CHALLENGE;
                ev.data.guard_challenge.request_id = req_id;
                ev.data.guard_challenge.method = RS_GUARD_DEVICE_CONFIRMATION;
                ev.data.guard_challenge.reserved[1] = 1;
                self->emit_event(ev);
            });

        if (auth_res.error != RS_OK ||
            req->cancel_flag.load(std::memory_order_acquire) ||
            self->session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            self->cm_client_.disconnect(true);
            {
                std::lock_guard<std::mutex> slock(self->state_mutex_);
                if (self->session_epoch_.load(std::memory_order_acquire) == expected_epoch) {
                    self->set_state_locked(RS_CONN_OFFLINE, "auth_failed");
                }
            }
            self->emit_state_event(
                RS_CONN_OFFLINE, RS_CONN_CTX_NONE, auth_res.steam_eresult, false, 0.0, "auth_failed");
            if (self->claim_delivery(req)) {
                const rs_error_t err = req->cancel_flag.load(std::memory_order_acquire)
                    ? RS_ERR_CANCELLED
                    : (auth_res.error != RS_OK ? auth_res.error : RS_ERR_DISCONNECTED);
                self->invoke_callback_guarded([&]() {
                    deliver_err(req_id, err, auth_res.steam_eresult, auth_res.detail_code);
                });
            }
            return;
        }

        // Persist newly minted credentials in memory and emit RS_EVENT_CREDENTIALS once.
        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            self->credentials_.username = auth_res.credentials.account_name;
            self->credentials_.refresh_token = auth_res.credentials.refresh_token;
            self->credentials_.guard_data = auth_res.credentials.new_guard_data;
            self->credentials_.valid = true;
            self->token_state_.set_account_name(auth_res.credentials.account_name);
            self->token_state_.set_refresh_token(
                auth_res.credentials.refresh_token.as_string_view(), self->logger_);
            self->result_context_ = RS_CONN_CTX_LOGON_START;
            self->set_state_locked(RS_CONN_AUTHENTICATING, "logon");
        }

        {
            rs_event_t cred_ev{};
            cred_ev.kind = RS_EVENT_CREDENTIALS;
            cred_ev.data.credentials.request_id = req_id;
            cred_ev.data.credentials.username = auth_res.credentials.account_name.c_str();
            const std::string token_copy(auth_res.credentials.refresh_token.as_string_view());
            cred_ev.data.credentials.refresh_token = token_copy.c_str();
            self->emit_event(cred_ev);
        }

        self->emit_state_event(RS_CONN_AUTHENTICATING, RS_CONN_CTX_LOGON_START, 0, false, 0.0, "logon");

        const auto logon = self->perform_cm_logon(
            auth_res.credentials.account_name,
            auth_res.credentials.refresh_token,
            0,
            req->cancel_flag,
            std::chrono::seconds(20));

        if (self->session_epoch_.load(std::memory_order_acquire) != expected_epoch ||
            req->cancel_flag.load(std::memory_order_acquire)) {
            self->cm_client_.disconnect(true);
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { deliver_err(req_id, RS_ERR_CANCELLED, 0, "cancelled"); });
            }
            return;
        }

        if (logon.error != RS_OK) {
            if (core::eresult_invalidates_credentials(logon.steam_eresult) ||
                core::eresult_is_remote_kick(logon.steam_eresult)) {
                self->apply_logoff(logon.steam_eresult, true);
            } else {
                {
                    std::lock_guard<std::mutex> slock(self->state_mutex_);
                    self->last_steam_eresult_ = static_cast<uint32_t>(logon.steam_eresult);
                    self->result_context_ = RS_CONN_CTX_LOGON_RESPONSE;
                    self->set_state_locked(RS_CONN_OFFLINE, "logon_failed");
                }
                self->emit_state_event(
                    RS_CONN_OFFLINE,
                    RS_CONN_CTX_LOGON_RESPONSE,
                    static_cast<uint32_t>(logon.steam_eresult),
                    false,
                    0.0,
                    "logon_failed");
            }
            self->cm_client_.disconnect(true);
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() {
                    deliver_err(req_id, logon.error, static_cast<uint32_t>(logon.steam_eresult), logon.detail_code);
                });
            }
            return;
        }

        const uint64_t sid = self->cm_client_.steam_id();
        self->friends_.set_self(sid, auth_res.credentials.account_name);
        self->send_persona_status(RS_PERSONA_ONLINE);

        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            self->automatic_restart_suppressed_ = false;
            self->last_steam_eresult_ = static_cast<uint32_t>(core::EResult::OK);
            self->result_context_ = RS_CONN_CTX_LOGON_RESPONSE;
            self->retry_after_sec_ = 0.0;
            self->has_playing_session_ = false;
            self->set_state_locked(RS_CONN_ONLINE, "logon_success");
        }

        self->emit_state_event(
            RS_CONN_ONLINE,
            RS_CONN_CTX_LOGON_RESPONSE,
            static_cast<uint32_t>(core::EResult::OK),
            false,
            0.0,
            "logon_success");
        self->emit_persona_event();

        const auto account = self->to_c_account(self->friends_.self_persona());
        if (self->claim_delivery(req)) {
            const rs_result_info_t ok = core::make_ok_result_info();
            self->invoke_callback_guarded([&]() { cb(req_id, &ok, &account, ctx); });
        }
    });

    if (!spawned) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }
    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::begin_credentials_auth(
    const std::string& username,
    core::SecretBuffer password,
    const std::string& device_friendly_name,
    bool persistent_session,
    rs_request_id_t* out_req_id,
    rs_auth_callback_t cb,
    void* ctx) {
    if (username.empty() || username.size() > 64 ||
        password.empty() || password.size() > 1024 ||
        !out_req_id || !cb) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;
    if (destroying_.load(std::memory_order_acquire)) {
        return RS_ERR_NOT_INITIALIZED;
    }

    auto deliver_err = [cb, ctx](rs_request_id_t id, rs_error_t err, uint32_t eresult, std::string_view detail) {
        const rs_result_info_t info = core::make_result_info(err, eresult, RS_FAIL_REASON_NONE, 0, detail);
        cb(id, &info, nullptr, ctx);
    };

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, deliver_err](rs_error_t err) {
        deliver_err(req_id, err, 0, "cancelled");
    };
    req->on_cancel = [this, req_id]() {
        {
            std::lock_guard<std::mutex> lock(guard_mutex_);
            if (pending_guard_.request_id == req_id) {
                guard_sm_.cancel();
                guard_cv_.notify_all();
            }
        }
        {
            std::lock_guard<std::mutex> lock(logon_mutex_);
            logon_cv_.notify_all();
        }
    };

    auto self = shared_from_this();
    const std::string friendly = device_friendly_name.empty()
        ? config_.device_friendly_name
        : device_friendly_name;
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? std::max<uint32_t>(config_.request_timeout_sec, 60u) : 120u);

    auto pw_ptr = std::make_shared<core::SecretBuffer>(std::move(password));

    const bool spawned = spawn_worker([self, req, req_id, username, pw_ptr, friendly, persistent_session, timeout, cb, ctx, deliver_err]() {
        if (req->cancel_flag.load(std::memory_order_acquire)) {
            pw_ptr->clear();
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { deliver_err(req_id, RS_ERR_CANCELLED, 0, "cancelled"); });
            }
            return;
        }

        std::unique_lock<std::mutex> life(self->lifecycle_mutex_, std::try_to_lock);
        if (!life.owns_lock()) {
            pw_ptr->clear();
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { deliver_err(req_id, RS_ERR_BUSY, 0, "busy"); });
            }
            return;
        }

        std::string saved_guard_data;
        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            if (self->state_ == RS_CONN_ONLINE) {
                pw_ptr->clear();
                life.unlock();
                const auto account = self->to_c_account(self->friends_.self_persona());
                if (self->claim_delivery(req)) {
                    const rs_result_info_t ok = core::make_ok_result_info();
                    self->invoke_callback_guarded([&]() { cb(req_id, &ok, &account, ctx); });
                }
                return;
            }
            saved_guard_data = self->credentials_.guard_data;
            self->automatic_restart_suppressed_ = true;
            self->stop_reconnect_locked();
            self->session_epoch_.fetch_add(1, std::memory_order_acq_rel);
            self->result_context_ = RS_CONN_CTX_TRANSPORT_CLEANUP;
            self->last_steam_eresult_ = 0;
        }

        const uint64_t expected_epoch = self->session_epoch_.load(std::memory_order_acquire);

        self->cm_client_.disconnect(true);
        self->reset_session_services(false);

        if (req->cancel_flag.load(std::memory_order_acquire) ||
            self->session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            pw_ptr->clear();
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { deliver_err(req_id, RS_ERR_CANCELLED, 0, "cancelled"); });
            }
            return;
        }

        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            self->result_context_ = RS_CONN_CTX_TRANSPORT_CONNECT;
            self->set_state_locked(RS_CONN_CONNECTING, "explicit_connect");
        }
        self->emit_state_event(
            RS_CONN_CONNECTING, RS_CONN_CTX_TRANSPORT_CONNECT, 0, false, 0.0, "explicit_connect");

        if (!self->cm_client_.connect(std::chrono::seconds(10))) {
            pw_ptr->clear();
            const bool cancelled = req->cancel_flag.load(std::memory_order_acquire);
            {
                std::lock_guard<std::mutex> slock(self->state_mutex_);
                if (self->session_epoch_.load(std::memory_order_acquire) == expected_epoch) {
                    self->set_state_locked(RS_CONN_OFFLINE, "connect_failed");
                }
            }
            self->emit_state_event(RS_CONN_OFFLINE, RS_CONN_CTX_TRANSPORT_CONNECT, 0, false, 0.0, "connect_failed");
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() {
                    deliver_err(req_id, cancelled ? RS_ERR_CANCELLED : RS_ERR_NETWORK, 0, "connect_failed");
                });
            }
            return;
        }

        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            self->set_state_locked(RS_CONN_AUTHENTICATING, "explicit_authentication");
        }
        self->emit_state_event(
            RS_CONN_AUTHENTICATING, RS_CONN_CTX_NONE, 0, false, 0.0, "explicit_authentication");

        auth::CredentialsAuthRequest cred_req;
        cred_req.username = username;
        cred_req.password = std::move(*pw_ptr);
        pw_ptr->clear();
        cred_req.device_friendly_name = friendly;
        cred_req.persistent_session = persistent_session;
        cred_req.guard_data = std::move(saved_guard_data);
        cred_req.timeout = timeout;

        auto guard_provider = [self, req_id, &req, expected_epoch](
            uint8_t offered, rs_guard_method_t preferred, bool previous_incorrect,
            auth::PasswordAuth::TimePoint next_poll, auth::PasswordAuth::TimePoint deadline,
            rs_guard_method_t& method, std::string& code) -> rs_error_t {
            std::unique_lock lock(self->guard_mutex_);
            auto& pending = self->pending_guard_;
            auto& guard = self->guard_sm_;
            if (pending.request_id == RS_REQUEST_ID_INVALID) {
                const auto err = guard.begin(preferred, make_random_uuid_str(), {}, false, offered);
                if (err != RS_OK) return err;
                pending.request_id = req_id;
                pending.deadline = deadline;
                pending.announce = true;
            } else if (pending.request_id != req_id) {
                return RS_ERR_BUSY;
            } else if (previous_incorrect) {
                const auto err = guard.retry_after_rejection(make_random_uuid_str());
                if (err != RS_OK) return err;
                pending.announce = true;
            }

            while (true) {
                if (req->cancel_flag.load(std::memory_order_acquire) ||
                    self->destroying_.load(std::memory_order_acquire) ||
                    self->session_epoch_.load(std::memory_order_acquire) != expected_epoch ||
                    guard.state() == auth::GuardChallengeState::Cancelled) return RS_ERR_CANCELLED;
                if (guard.state() == auth::GuardChallengeState::Exhausted) return RS_ERR_RATE_LIMITED;
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    guard.expire();
                    return RS_ERR_TIMEOUT;
                }
                method = guard.method();
                if (pending.announce) {
                    pending.announce = false;
                    rs_event_t event{};
                    event.kind = RS_EVENT_GUARD_CHALLENGE;
                    auto& prompt = event.data.guard_challenge;
                    prompt.request_id = req_id;
                    prompt.method = method;
                    prompt.previous_incorrect = guard.previous_incorrect();
                    prompt.reserved[0] = guard.offered();
                    core::copy_bounded(prompt.challenge_id, guard.challenge().challenge_id);
                    core::copy_bounded(prompt.instructions, method == RS_GUARD_DEVICE_CONFIRMATION
                        ? "Approve the sign-in in the Steam mobile app." : method == RS_GUARD_EMAIL_CODE
                        ? "Enter the Steam Guard email code." : "Enter the Steam Guard authenticator code.");
                    // The client may select a method or submit synchronously in its callback.
                    lock.unlock();
                    self->emit_event(event);
                    lock.lock();
                    continue;
                }
                if (guard.state() == auth::GuardChallengeState::Submitted) {
                    code = std::move(pending.code);
                    return RS_OK;
                }
                const bool push = method == RS_GUARD_DEVICE_CONFIRMATION;
                if (push && now >= next_poll) return RS_OK;
                self->guard_cv_.wait_until(lock, push ? std::min(deadline, next_poll) : deadline);
            }
        };

        auto auth_res = auth::PasswordAuth::authenticate(
            self->cm_client_, self->logger_, cred_req, guard_provider, req->cancel_flag);
        cred_req.password.clear();

        {
            std::lock_guard<std::mutex> glock(self->guard_mutex_);
            self->pending_guard_ = {};
            if (auth_res.error == RS_OK) {
                if (self->guard_sm_.state() == auth::GuardChallengeState::AwaitingConfirmation) {
                    self->guard_sm_.confirm_device_approval();
                } else if (self->guard_sm_.state() == auth::GuardChallengeState::Submitted) {
                    self->guard_sm_.record_verification_result(true, false);
                }
            } else {
                self->guard_sm_.reset();
            }
        }

        if (auth_res.error != RS_OK ||
            req->cancel_flag.load(std::memory_order_acquire) ||
            self->session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            self->cm_client_.disconnect(true);
            {
                std::lock_guard<std::mutex> slock(self->state_mutex_);
                if (self->session_epoch_.load(std::memory_order_acquire) == expected_epoch) {
                    self->set_state_locked(RS_CONN_OFFLINE, "auth_failed");
                }
            }
            self->emit_state_event(
                RS_CONN_OFFLINE, RS_CONN_CTX_NONE, auth_res.steam_eresult, false, 0.0, "auth_failed");
            if (self->claim_delivery(req)) {
                const rs_error_t err = req->cancel_flag.load(std::memory_order_acquire)
                    ? RS_ERR_CANCELLED
                    : (auth_res.error != RS_OK ? auth_res.error : RS_ERR_DISCONNECTED);
                self->invoke_callback_guarded([&]() {
                    deliver_err(req_id, err, auth_res.steam_eresult, auth_res.detail_code);
                });
            }
            return;
        }

        const std::string acct_name = auth_res.credentials.account_name.empty()
            ? username
            : auth_res.credentials.account_name;

        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            self->credentials_.username = acct_name;
            self->credentials_.refresh_token = auth_res.credentials.refresh_token;
            if (!auth_res.credentials.new_guard_data.empty()) {
                self->credentials_.guard_data = auth_res.credentials.new_guard_data;
            }
            self->credentials_.valid = true;
            self->token_state_.set_account_name(acct_name);
            self->token_state_.set_refresh_token(
                auth_res.credentials.refresh_token.as_string_view(), self->logger_);
            self->result_context_ = RS_CONN_CTX_LOGON_START;
            self->set_state_locked(RS_CONN_AUTHENTICATING, "logon");
        }

        {
            rs_event_t cred_ev{};
            cred_ev.kind = RS_EVENT_CREDENTIALS;
            cred_ev.data.credentials.request_id = req_id;
            cred_ev.data.credentials.username = acct_name.c_str();
            const std::string token_copy(auth_res.credentials.refresh_token.as_string_view());
            cred_ev.data.credentials.refresh_token = token_copy.c_str();
            self->emit_event(cred_ev);
        }

        self->emit_state_event(RS_CONN_AUTHENTICATING, RS_CONN_CTX_LOGON_START, 0, false, 0.0, "logon");

        const auto logon = self->perform_cm_logon(
            acct_name,
            auth_res.credentials.refresh_token,
            0,
            req->cancel_flag,
            std::chrono::seconds(20));

        if (self->session_epoch_.load(std::memory_order_acquire) != expected_epoch ||
            req->cancel_flag.load(std::memory_order_acquire)) {
            self->cm_client_.disconnect(true);
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { deliver_err(req_id, RS_ERR_CANCELLED, 0, "cancelled"); });
            }
            return;
        }

        if (logon.error != RS_OK) {
            if (core::eresult_invalidates_credentials(logon.steam_eresult) ||
                core::eresult_is_remote_kick(logon.steam_eresult)) {
                self->apply_logoff(logon.steam_eresult, true);
            } else {
                {
                    std::lock_guard<std::mutex> slock(self->state_mutex_);
                    self->last_steam_eresult_ = static_cast<uint32_t>(logon.steam_eresult);
                    self->result_context_ = RS_CONN_CTX_LOGON_RESPONSE;
                    self->set_state_locked(RS_CONN_OFFLINE, "logon_failed");
                }
                self->emit_state_event(
                    RS_CONN_OFFLINE,
                    RS_CONN_CTX_LOGON_RESPONSE,
                    static_cast<uint32_t>(logon.steam_eresult),
                    false,
                    0.0,
                    "logon_failed");
            }
            self->cm_client_.disconnect(true);
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() {
                    deliver_err(req_id, logon.error, static_cast<uint32_t>(logon.steam_eresult), logon.detail_code);
                });
            }
            return;
        }

        const uint64_t sid = self->cm_client_.steam_id();
        self->friends_.set_self(sid, acct_name);
        self->send_persona_status(RS_PERSONA_ONLINE);

        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            self->automatic_restart_suppressed_ = false;
            self->last_steam_eresult_ = static_cast<uint32_t>(core::EResult::OK);
            self->result_context_ = RS_CONN_CTX_LOGON_RESPONSE;
            self->retry_after_sec_ = 0.0;
            self->has_playing_session_ = false;
            self->set_state_locked(RS_CONN_ONLINE, "logon_success");
        }

        self->emit_state_event(
            RS_CONN_ONLINE,
            RS_CONN_CTX_LOGON_RESPONSE,
            static_cast<uint32_t>(core::EResult::OK),
            false,
            0.0,
            "logon_success");
        self->emit_persona_event();

        const auto account = self->to_c_account(self->friends_.self_persona());
        if (self->claim_delivery(req)) {
            const rs_result_info_t ok = core::make_ok_result_info();
            self->invoke_callback_guarded([&]() { cb(req_id, &ok, &account, ctx); });
        }
    });

    if (!spawned) {
        pw_ptr->clear();
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }
    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::select_guard_method(const std::string& challenge_id, rs_guard_method_t method) {
    if (challenge_id.empty() || challenge_id.size() > 63 ||
        !auth::GuardChallengeStateMachine::is_valid_method(method)) return RS_ERR_INVALID_ARG;
    if (destroying_.load(std::memory_order_acquire)) return RS_ERR_NOT_INITIALIZED;
    std::lock_guard lock(guard_mutex_);
    if (pending_guard_.request_id == RS_REQUEST_ID_INVALID ||
        challenge_id != guard_sm_.challenge().challenge_id) return RS_ERR_AUTH_REQUIRED;
    if (std::chrono::steady_clock::now() >= pending_guard_.deadline) return RS_ERR_TIMEOUT;
    if (pending_guard_.announce) return RS_ERR_BUSY;
    const auto status = guard_sm_.select_method(challenge_id, method, make_random_uuid_str());
    if (status == RS_OK) {
        pending_guard_.announce = true;
        guard_cv_.notify_all();
    }
    return status;
}

rs_error_t ProfileSession::submit_guard_code(
    const std::string& challenge_id,
    const std::string& code,
    rs_request_id_t* out_req_id,
    rs_status_callback_t cb,
    void* ctx) {
    if (challenge_id.empty() || challenge_id.size() > 63 ||
        !is_alnum_guard_code(code) || !out_req_id || !cb) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;
    if (destroying_.load(std::memory_order_acquire)) {
        return RS_ERR_NOT_INITIALIZED;
    }

    {
        std::lock_guard lock(guard_mutex_);
        if (pending_guard_.request_id == RS_REQUEST_ID_INVALID ||
            challenge_id != guard_sm_.challenge().challenge_id) return RS_ERR_AUTH_REQUIRED;
        if (std::chrono::steady_clock::now() >= pending_guard_.deadline) return RS_ERR_TIMEOUT;
        if (pending_guard_.announce) return RS_ERR_BUSY;
        std::string normalized;
        const auto status = guard_sm_.submit_code(challenge_id, code, normalized);
        if (status == RS_OK) pending_guard_.code = std::move(normalized);
        guard_cv_.notify_all();
        if (status != RS_OK) return status;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, ctx);
    };

    auto self = shared_from_this();
    if (!spawn_worker([self, req, req_id, cb, ctx]() {
        if (self->claim_delivery(req)) {
            const rs_result_info_t ok = core::make_ok_result_info();
            self->invoke_callback_guarded([&]() { cb(req_id, &ok, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::connect_with_token(
    const std::string& username,
    core::SecretBuffer refresh_token,
    uint32_t login_id,
    uint32_t flags,
    rs_request_id_t* out_req_id,
    rs_connect_callback_t cb,
    void* ctx) {
    (void)flags;
    if (username.empty() || username.size() > 64 ||
        refresh_token.empty() || refresh_token.size() > 8192 ||
        !out_req_id || !cb) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;
    if (destroying_.load(std::memory_order_acquire)) {
        return RS_ERR_NOT_INITIALIZED;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, false, ctx);
    };
    req->on_cancel = [this]() {
        std::lock_guard<std::mutex> lock(logon_mutex_);
        logon_cv_.notify_all();
    };

    auto self = shared_from_this();
    auto token_ptr = std::make_shared<core::SecretBuffer>(std::move(refresh_token));
    const bool spawned = spawn_worker([self, req, req_id, username, token_ptr, login_id, cb, ctx]() {
        auto deliver_err = [&](rs_error_t err, uint32_t eresult, std::string_view detail) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(err, eresult, RS_FAIL_REASON_NONE, 0, detail);
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, false, ctx); });
            }
        };

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            token_ptr->clear();
            deliver_err(RS_ERR_CANCELLED, 0, "cancelled");
            return;
        }

        std::unique_lock<std::mutex> life(self->lifecycle_mutex_, std::try_to_lock);
        if (!life.owns_lock()) {
            token_ptr->clear();
            deliver_err(RS_ERR_BUSY, 0, "busy");
            return;
        }

        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            if (self->state_ == RS_CONN_ONLINE) {
                token_ptr->clear();
                life.unlock();
                const auto account = self->to_c_account(self->friends_.self_persona());
                if (self->claim_delivery(req)) {
                    const rs_result_info_t ok = core::make_ok_result_info();
                    self->invoke_callback_guarded([&]() { cb(req_id, &ok, &account, true, ctx); });
                }
                return;
            }
            self->automatic_restart_suppressed_ = true;
            self->stop_reconnect_locked();
            self->session_epoch_.fetch_add(1, std::memory_order_acq_rel);
            self->credentials_.username = username;
            self->credentials_.refresh_token = *token_ptr;
            self->credentials_.valid = true;
            self->token_state_.set_account_name(username);
            self->token_state_.set_refresh_token(token_ptr->as_string_view(), self->logger_);
            if (login_id != 0) {
                self->default_login_id_ = login_id;
            }
            self->last_steam_eresult_ = 0;
            self->result_context_ = RS_CONN_CTX_TRANSPORT_CLEANUP;
        }
        token_ptr->clear();

        const uint64_t expected_epoch = self->session_epoch_.load(std::memory_order_acquire);

        self->cm_client_.disconnect(true);
        self->reset_session_services(false);

        if (req->cancel_flag.load(std::memory_order_acquire) ||
            self->session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            deliver_err(RS_ERR_CANCELLED, 0, "cancelled");
            return;
        }

        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            self->result_context_ = RS_CONN_CTX_TRANSPORT_CONNECT;
            self->set_state_locked(RS_CONN_CONNECTING, "explicit_connect");
        }
        self->emit_state_event(
            RS_CONN_CONNECTING, RS_CONN_CTX_TRANSPORT_CONNECT, 0, false, 0.0, "explicit_connect");

        if (!self->cm_client_.connect(std::chrono::seconds(15))) {
            const bool cancelled = req->cancel_flag.load(std::memory_order_acquire);
            bool enter_reconnect = false;
            {
                std::lock_guard<std::mutex> slock(self->state_mutex_);
                if (!cancelled &&
                    self->session_epoch_.load(std::memory_order_acquire) == expected_epoch &&
                    self->credentials_.valid) {
                    self->automatic_restart_suppressed_ = false;
                    self->set_state_locked(RS_CONN_RECONNECTING, "startup_retry");
                    self->start_reconnect_locked(false);
                    enter_reconnect = true;
                } else if (self->session_epoch_.load(std::memory_order_acquire) == expected_epoch) {
                    self->set_state_locked(RS_CONN_OFFLINE, "connect_failed");
                }
            }
            if (enter_reconnect) {
                self->emit_state_event(
                    RS_CONN_RECONNECTING, RS_CONN_CTX_TRANSPORT_CONNECT, 0, false, 0.0, "startup_retry");
            } else {
                self->emit_state_event(
                    RS_CONN_OFFLINE, RS_CONN_CTX_TRANSPORT_CONNECT, 0, false, 0.0, "connect_failed");
            }
            deliver_err(cancelled ? RS_ERR_CANCELLED : RS_ERR_NETWORK, 0, "connect_failed");
            return;
        }

        if (req->cancel_flag.load(std::memory_order_acquire) ||
            self->session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            self->cm_client_.disconnect(true);
            deliver_err(RS_ERR_CANCELLED, 0, "cancelled");
            return;
        }

        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            self->result_context_ = RS_CONN_CTX_LOGON_START;
            self->set_state_locked(RS_CONN_AUTHENTICATING, "logon");
        }
        self->emit_state_event(RS_CONN_AUTHENTICATING, RS_CONN_CTX_LOGON_START, 0, false, 0.0, "logon");

        core::SecretBuffer active_token;
        uint32_t eff_login_id = 0;
        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            active_token = self->credentials_.refresh_token;
            eff_login_id = self->default_login_id_;
        }

        const auto logon = self->perform_cm_logon(
            username, active_token, eff_login_id, req->cancel_flag, std::chrono::seconds(20));
        active_token.clear();

        if (req->cancel_flag.load(std::memory_order_acquire) ||
            self->session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            self->cm_client_.disconnect(true);
            deliver_err(RS_ERR_CANCELLED, 0, "cancelled");
            return;
        }

        if (logon.error != RS_OK) {
            self->cm_client_.disconnect(true);
            if (core::eresult_invalidates_credentials(logon.steam_eresult) ||
                core::eresult_is_remote_kick(logon.steam_eresult)) {
                self->apply_logoff(logon.steam_eresult, true);
            } else if (core::eresult_is_startup_transient(logon.steam_eresult)) {
                bool enter_reconnect = false;
                {
                    std::lock_guard<std::mutex> slock(self->state_mutex_);
                    if (self->session_epoch_.load(std::memory_order_acquire) == expected_epoch &&
                        self->credentials_.valid) {
                        self->last_steam_eresult_ = static_cast<uint32_t>(logon.steam_eresult);
                        self->result_context_ = RS_CONN_CTX_LOGON_RESPONSE;
                        self->automatic_restart_suppressed_ = false;
                        self->set_state_locked(RS_CONN_RECONNECTING, "startup_retry");
                        self->start_reconnect_locked(false);
                        enter_reconnect = true;
                    }
                }
                if (enter_reconnect) {
                    self->emit_state_event(
                        RS_CONN_RECONNECTING,
                        RS_CONN_CTX_LOGON_RESPONSE,
                        static_cast<uint32_t>(logon.steam_eresult),
                        false,
                        0.0,
                        "startup_retry");
                }
            } else {
                {
                    std::lock_guard<std::mutex> slock(self->state_mutex_);
                    if (self->session_epoch_.load(std::memory_order_acquire) == expected_epoch) {
                        self->last_steam_eresult_ = static_cast<uint32_t>(logon.steam_eresult);
                        self->result_context_ = RS_CONN_CTX_LOGON_RESPONSE;
                        self->set_state_locked(RS_CONN_OFFLINE, "logon_failed");
                    }
                }
                self->emit_state_event(
                    RS_CONN_OFFLINE,
                    RS_CONN_CTX_LOGON_RESPONSE,
                    static_cast<uint32_t>(logon.steam_eresult),
                    false,
                    0.0,
                    "logon_failed");
            }
            deliver_err(logon.error, static_cast<uint32_t>(logon.steam_eresult), logon.detail_code);
            return;
        }

        const uint64_t sid = self->cm_client_.steam_id();
        self->friends_.set_self(sid, username);
        self->send_persona_status(RS_PERSONA_ONLINE);

        {
            std::lock_guard<std::mutex> slock(self->state_mutex_);
            self->automatic_restart_suppressed_ = false;
            self->last_steam_eresult_ = static_cast<uint32_t>(core::EResult::OK);
            self->result_context_ = RS_CONN_CTX_LOGON_RESPONSE;
            self->retry_after_sec_ = 0.0;
            self->has_playing_session_ = false;
            self->set_state_locked(RS_CONN_ONLINE, "logon_success");
        }

        self->emit_state_event(
            RS_CONN_ONLINE,
            RS_CONN_CTX_LOGON_RESPONSE,
            static_cast<uint32_t>(core::EResult::OK),
            false,
            0.0,
            "logon_success");
        self->emit_persona_event();

        const auto account = self->to_c_account(self->friends_.self_persona());
        if (self->claim_delivery(req)) {
            const rs_result_info_t ok = core::make_ok_result_info();
            self->invoke_callback_guarded([&]() { cb(req_id, &ok, &account, false, ctx); });
        }
    });

    if (!spawned) {
        token_ptr->clear();
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }
    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::reconnect(
    rs_request_id_t* out_req_id,
    rs_connect_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;
    if (destroying_.load(std::memory_order_acquire)) {
        return RS_ERR_NOT_INITIALIZED;
    }

    std::string username;
    core::SecretBuffer token;
    uint32_t login_id = 0;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (state_ == RS_CONN_ONLINE) {
            auto req = create_request([](rs_error_t) {});
            const rs_request_id_t req_id = req->id;
            req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
                const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                cb(req_id, &info, nullptr, false, ctx);
            };
            auto self = shared_from_this();
            const auto account = to_c_account(friends_.self_persona());
            if (!spawn_worker([self, req, req_id, account, cb, ctx]() {
                if (self->claim_delivery(req)) {
                    const rs_result_info_t ok = core::make_ok_result_info();
                    self->invoke_callback_guarded([&]() { cb(req_id, &ok, &account, true, ctx); });
                }
            })) {
                erase_request(req_id);
                return RS_ERR_NOT_INITIALIZED;
            }
            *out_req_id = req_id;
            return RS_OK;
        }
        if (!credentials_.valid || credentials_.username.empty() || credentials_.refresh_token.empty()) {
            return RS_ERR_AUTH_REQUIRED;
        }
        username = credentials_.username;
        token = credentials_.refresh_token;
        login_id = default_login_id_;
    }

    return connect_with_token(username, std::move(token), login_id, 0, out_req_id, cb, ctx);
}

rs_error_t ProfileSession::go_offline(
    rs_request_id_t* out_req_id,
    rs_status_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;
    if (destroying_.load(std::memory_order_acquire)) {
        return RS_ERR_NOT_INITIALIZED;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, ctx);
    };

    auto self = shared_from_this();
    if (!spawn_worker([self, req, req_id, cb, ctx]() {
        {
            std::lock_guard<std::mutex> lock(self->state_mutex_);
            self->automatic_restart_suppressed_ = true;
            self->was_online_before_sleep_ = false;
            self->session_epoch_.fetch_add(1, std::memory_order_acq_rel);
            self->stop_reconnect_locked();
            self->retry_after_sec_ = 0.0;
            self->set_state_locked(RS_CONN_OFFLINE, "manual_offline");
        }
        self->emit_state_event(RS_CONN_OFFLINE, RS_CONN_CTX_NONE, 0, false, 0.0, "manual_offline");

        {
            std::lock_guard<std::mutex> life(self->lifecycle_mutex_);
            if (self->cm_client_.is_connected()) {
                CMsgClientLogOff msg;
                std::vector<uint8_t> body;
                serialize_proto(msg, body);
                ::CMsgProtoBufHeader hdr;
                self->cm_client_.send_proto(protocol::EMsg::ClientLogOff, std::move(hdr), body);
            }
            self->cm_client_.disconnect(true);
            self->reset_session_services(false);
        }

        if (self->claim_delivery(req)) {
            const rs_result_info_t ok = core::make_ok_result_info();
            self->invoke_callback_guarded([&]() { cb(req_id, &ok, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::logout(
    bool forget_credentials,
    rs_request_id_t* out_req_id,
    rs_status_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;
    if (destroying_.load(std::memory_order_acquire)) {
        return RS_ERR_NOT_INITIALIZED;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, ctx);
    };

    auto self = shared_from_this();
    if (!spawn_worker([self, req, req_id, forget_credentials, cb, ctx]() {
        {
            std::lock_guard<std::mutex> lock(self->state_mutex_);
            self->automatic_restart_suppressed_ = true;
            self->was_online_before_sleep_ = false;
            self->session_epoch_.fetch_add(1, std::memory_order_acq_rel);
            self->stop_reconnect_locked();
            self->retry_after_sec_ = 0.0;
            if (forget_credentials) {
                self->credentials_.refresh_token.clear();
                self->credentials_.username.clear();
                self->credentials_.guard_data.clear();
                self->credentials_.valid = false;
                self->token_state_.clear();
            }
            self->set_state_locked(RS_CONN_LOGGED_OUT, "explicit_logout");
        }
        self->emit_state_event(
            RS_CONN_LOGGED_OUT, RS_CONN_CTX_NONE, 0, forget_credentials, 0.0, "explicit_logout");

        {
            std::lock_guard<std::mutex> life(self->lifecycle_mutex_);
            if (self->cm_client_.is_connected()) {
                CMsgClientLogOff msg;
                std::vector<uint8_t> body;
                serialize_proto(msg, body);
                ::CMsgProtoBufHeader hdr;
                self->cm_client_.send_proto(protocol::EMsg::ClientLogOff, std::move(hdr), body);
            }
            self->cm_client_.disconnect(true);
            self->reset_session_services(forget_credentials);
        }

        if (self->claim_delivery(req)) {
            const rs_result_info_t ok = core::make_ok_result_info();
            self->invoke_callback_guarded([&]() { cb(req_id, &ok, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::cancel_request(rs_request_id_t req_id) {
    if (req_id == RS_REQUEST_ID_INVALID) {
        return RS_ERR_INVALID_ARG;
    }
    std::shared_ptr<ActiveRequest> req;
    {
        std::lock_guard<std::mutex> lock(requests_mutex_);
        auto it = active_requests_.find(req_id);
        if (it == active_requests_.end()) {
            return RS_OK; // Idempotent
        }
        req = it->second;
    }
    req->cancel_flag.store(true, std::memory_order_release);
    if (req->on_cancel) {
        try {
            req->on_cancel();
        } catch (...) {
        }
    }
    return RS_OK;
}

rs_error_t ProfileSession::get_snapshot(rs_session_snapshot_t** out_snapshot) {
    if (!out_snapshot) {
        return RS_ERR_INVALID_ARG;
    }
    *out_snapshot = nullptr;
    if (destroying_.load(std::memory_order_acquire)) {
        return RS_ERR_NOT_INITIALIZED;
    }

    auto* snap = static_cast<rs_session_snapshot_t*>(std::calloc(1, sizeof(rs_session_snapshot_t)));
    if (!snap) {
        return RS_ERR_INTERNAL;
    }
    snap->header = RS_STRUCT_HEADER_INIT(rs_session_snapshot_t);

    bool online = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        snap->connection_state = state_;
        snap->result_context = result_context_;
        snap->last_steam_eresult = last_steam_eresult_;
        snap->session_epoch = session_epoch_.load(std::memory_order_acquire);
        snap->retry_after_sec = retry_after_sec_;
        snap->backend_session_ready = false;
        core::copy_bounded(snap->reason, reason_);
        online = (state_ == RS_CONN_ONLINE);
        if (online && has_playing_session_) {
            snap->has_playing_session = true;
            snap->playing_session.playing_blocked = playing_blocked_;
            snap->playing_session.playing_app_id = playing_app_id_;
        }
    }

    if (online) {
        const auto self = friends_.self_persona();
        if (self.steam_id != 0) {
            snap->has_account = true;
            snap->account = to_c_account(self);
        }
        const auto friend_list = friends_.snapshot_friends();
        if (!friend_list.empty()) {
            auto* arr = static_cast<rs_friend_info_t*>(
                std::calloc(friend_list.size(), sizeof(rs_friend_info_t)));
            if (!arr) {
                free_session_snapshot(snap);
                return RS_ERR_INTERNAL;
            }
            for (size_t i = 0; i < friend_list.size(); ++i) {
                arr[i] = to_c_friend(friend_list[i]);
            }
            snap->friend_count = static_cast<uint32_t>(friend_list.size());
            snap->friends = arr;
        }
        const auto invite_list = game_invites_.snapshot();
        if (!invite_list.empty()) {
            auto* inv_arr = static_cast<rs_game_invite_t*>(
                std::calloc(invite_list.size(), sizeof(rs_game_invite_t)));
            if (!inv_arr) {
                free_session_snapshot(snap);
                return RS_ERR_INTERNAL;
            }
            for (size_t i = 0; i < invite_list.size(); ++i) {
                inv_arr[i] = invite_list[i].to_c_struct();
            }
            snap->invite_count = static_cast<uint32_t>(invite_list.size());
            snap->invites = inv_arr;
        }
    }

    *out_snapshot = snap;
    return RS_OK;
}

rs_error_t ProfileSession::fetch_library(
    bool paged,
    bool include_free_sub,
    bool include_played_free_games,
    uint32_t page_size,
    std::string language,
    rs_request_id_t* out_req_id,
    rs_library_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;
    if (destroying_.load(std::memory_order_acquire)) {
        return RS_ERR_NOT_INITIALIZED;
    }

    uint64_t expected_epoch = 0;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (state_ != RS_CONN_ONLINE) {
            return RS_ERR_NOT_ONLINE;
        }
        expected_epoch = session_epoch_.load(std::memory_order_acquire);
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    library::LibraryFetchOptions opts;
    opts.paged = paged;
    opts.include_free_sub = include_free_sub;
    opts.include_played_free_games = include_played_free_games;
    opts.page_size = page_size == 0 ? 250u : page_size;
    opts.language = language.empty() ? std::string("english") : std::move(language);

    if (!spawn_worker([self, req, req_id, expected_epoch, opts, cb, ctx]() {
        bool terminal_sent = false;
        auto result = library::LibraryAggregator::collect(
            self->cm_client_,
            self->license_list_,
            self->pics_,
            &self->pics_cache_,
            &self->entitlement_cache_,
            expected_epoch,
            self->logger_,
            opts,
            [&](const library::AggregatedLibraryPage& agg) {
                const auto& page = agg.page;
                if (req->cancel_flag.load(std::memory_order_acquire) ||
                    self->session_epoch_.load(std::memory_order_acquire) != expected_epoch ||
                    req->delivered.load(std::memory_order_acquire)) return;

                std::unique_ptr<rs_library_snapshot_t, decltype(&free_library_snapshot)> snapshot(
                    allocate_library_snapshot(page, &agg.size_overviews), free_library_snapshot);
                if (!snapshot) {
                    if (self->claim_delivery(req)) {
                        terminal_sent = true;
                        const rs_result_info_t error = core::make_result_info(RS_ERR_INTERNAL, 0,
                            RS_FAIL_REASON_NONE, 0, "oom");
                        self->invoke_callback_guarded([&]() { cb(req_id, &error, nullptr, ctx); });
                    }
                    return;
                }
                if (page.is_final_page) {
                    if (!self->claim_delivery(req)) return;
                    terminal_sent = true;
                }
                const rs_result_info_t ok = core::make_ok_result_info();
                self->invoke_callback_guarded([&]() { cb(req_id, &ok, snapshot.get(), ctx); });
            },
            req->cancel_flag);

        if (!terminal_sent && self->claim_delivery(req)) {
            const rs_error_t err = (self->session_epoch_.load(std::memory_order_acquire) != expected_epoch)
                ? RS_ERR_DISCONNECTED
                : (req->cancel_flag.load(std::memory_order_acquire) ? RS_ERR_CANCELLED : result.error);
            const rs_result_info_t info = core::make_result_info(
                err != RS_OK ? err : RS_ERR_INTERNAL,
                result.steam_eresult,
                RS_FAIL_REASON_NONE,
                0,
                result.detail_code);
            self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::fetch_friends(
    uint32_t offset,
    uint32_t limit,
    rs_request_id_t* out_req_id,
    rs_friends_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;
    if (destroying_.load(std::memory_order_acquire)) {
        return RS_ERR_NOT_INITIALIZED;
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (state_ != RS_CONN_ONLINE) {
            return RS_ERR_NOT_ONLINE;
        }
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    if (!spawn_worker([self, req, req_id, offset, limit, cb, ctx]() {
        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        uint32_t total = 0;
        uint32_t next_off = 0;
        bool has_more = false;
        auto page = self->friends_.fetch_page(offset, limit, total, next_off, has_more);
        rs_friends_snapshot_t* snap = allocate_friends_snapshot(page, total, offset, next_off, has_more);
        if (!snap) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "oom");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (self->claim_delivery(req)) {
            const rs_result_info_t ok = core::make_ok_result_info();
            self->invoke_callback_guarded([&]() { cb(req_id, &ok, snap, ctx); });
        }
        free_friends_snapshot(snap);
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::set_presence(
    rs_persona_state_t persona_state,
    rs_request_id_t* out_req_id,
    rs_status_callback_t cb,
    void* ctx) {
    if (persona_state > RS_PERSONA_INVISIBLE || !out_req_id || !cb) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;
    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const auto admission = require_online_epoch(expected_epoch, self_steam_id);
    if (admission != RS_OK) return admission;

    if (persona_state == RS_PERSONA_OFFLINE) {
        return go_offline(out_req_id, cb, ctx);
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, ctx);
    };

    auto self = shared_from_this();
    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, persona_state, cb, ctx]() {
        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, ctx); });
            }
            return;
        }
        if (!self->is_current_online_epoch(expected_epoch, self_steam_id)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, ctx); });
            }
            return;
        }
        if (!self->send_persona_status(persona_state)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(RS_ERR_NETWORK, 0, RS_FAIL_REASON_NONE, 0, "presence_unavailable");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, ctx); });
            }
            return;
        }
        self->emit_persona_event();
        if (self->claim_delivery(req)) {
            const rs_result_info_t ok = core::make_ok_result_info();
            self->invoke_callback_guarded([&]() { cb(req_id, &ok, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::fetch_catalog_details(
    rs_app_id_t app_id,
    bool bypass_cache,
    std::string language,
    rs_request_id_t* out_req_id,
    rs_catalog_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb || app_id == RS_APP_ID_INVALID) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    std::string norm_lang = language.empty() ? std::string("english") : std::move(language);
    if (!library::PublicCatalogHTTP::normalize_language(norm_lang).has_value()) {
        return RS_ERR_INVALID_ARG;
    }

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    if (!spawn_worker([self, req, req_id, expected_epoch, app_id, bypass_cache, norm_lang = std::move(norm_lang), cb, ctx]() {
        auto res = self->public_catalog_.fetch_details(
            app_id, norm_lang, bypass_cache, &req->cancel_flag);

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (self->session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }

        if (res.error != RS_OK || !res.details.has_value()) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    res.error != RS_OK ? res.error : RS_ERR_NOT_FOUND,
                    0,
                    RS_FAIL_REASON_NONE,
                    res.retry_after_sec,
                    res.detail_code);
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }

        library::CatalogDetailsModel model = std::move(*res.details);
        if (model.platforms_mask == 0) {
            if (auto cached = self->pics_cache_.get_app(app_id); cached && cached->kv.is_valid()) {
                const auto plats = content::DepotSelector::extract_pics_platforms(cached->kv);
                for (rs_platform_t p : plats) {
                    if (p == RS_PLATFORM_WINDOWS) model.platforms_mask |= RS_PLATFORM_MASK_WINDOWS;
                    else if (p == RS_PLATFORM_MACOS) model.platforms_mask |= RS_PLATFORM_MASK_MACOS;
                    else if (p == RS_PLATFORM_LINUX) model.platforms_mask |= RS_PLATFORM_MASK_LINUX;
                }
            }
        }

        rs_catalog_details_t* c_details = allocate_catalog_details(model);
        if (!c_details) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "oom");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }

        if (self->claim_delivery(req)) {
            const rs_result_info_t ok = core::make_ok_result_info();
            self->invoke_callback_guarded([&]() { cb(req_id, &ok, c_details, ctx); });
        }
        free_catalog_details(c_details);
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::authorize_game(
    rs_app_id_t app_id,
    uint32_t flags,
    rs_request_id_t* out_req_id,
    rs_game_auth_callback_t cb,
    void* ctx) {
    (void)flags;
    if (!out_req_id || !cb || app_id == RS_APP_ID_INVALID) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? config_.request_timeout_sec : 15u);

    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, app_id, timeout, cb, ctx]() {
        const auto eval = licensing::OwnershipTicket::fetch_and_evaluate(
            self->cm_client_, app_id, self->logger_, req->cancel_flag, timeout);

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (self->session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }

        if (eval.error != RS_OK) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    eval.error, eval.steam_eresult, RS_FAIL_REASON_NONE, 0, eval.stage);
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }

        if (eval.steam_id != self_steam_id || self->cm_client_.steam_id() != self_steam_id) {
            if (self->claim_delivery(req)) {
                const auto info = core::make_result_info(
                    RS_ERR_ACCOUNT_MISMATCH, 0, RS_FAIL_REASON_NONE, 0, "ownership_account_changed");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }

        rs_game_auth_result_t c_res{};
        c_res.header = RS_STRUCT_HEADER_INIT(rs_game_auth_result_t);
        c_res.app_id = eval.app_id;
        c_res.steam_eresult = eval.steam_eresult;
        c_res.steam_id = eval.steam_id;
        c_res.authorized = eval.authorized;
        c_res.ownership_ticket_received = eval.ownership_ticket_received;
        c_res.app_matched = eval.app_matched;
        c_res.steam_id_present = eval.steam_id_present;
        c_res.backend_session_ready = false;
        core::copy_bounded(c_res.ticket_sha256, eval.ticket_sha256);
        core::copy_bounded(c_res.stage, eval.stage);

        if (self->claim_delivery(req)) {
            const rs_result_info_t ok = core::make_ok_result_info();
            self->invoke_callback_guarded([&]() { cb(req_id, &ok, &c_res, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::get_install_size_overview(
    rs_app_id_t app_id,
    rs_platform_t platform,
    std::string branch,
    std::string language,
    std::string architecture,
    rs_request_id_t* out_req_id,
    rs_install_plan_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb || app_id == RS_APP_ID_INVALID) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    content::InstallPlanRequest ip_req;
    ip_req.app_id = app_id;
    ip_req.platform = platform;
    ip_req.branch = branch.empty() ? std::string("public") : std::move(branch);
    ip_req.language = language.empty() ? std::string("english") : std::move(language);
    ip_req.architecture = architecture.empty() ? std::string("64") : std::move(architecture);
    ip_req.mode = (ip_req.platform == RS_PLATFORM_LINUX ||
                   ip_req.branch != "public" ||
                   core::ascii_tolower(ip_req.language) != "english" ||
                   ip_req.architecture != "64")
        ? content::SelectionMode::Parameterized
        : content::SelectionMode::ReadyDownloadV1;

    std::string invalid_reason;
    if (!content::DepotSelector::validate_request(ip_req, invalid_reason)) {
        return RS_ERR_INVALID_ARG;
    }

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? config_.request_timeout_sec : 20u);

    if (!spawn_worker([self, req, req_id, expected_epoch, ip_req = std::move(ip_req), timeout, cb, ctx]() {
        const auto res = content::InstallSizePlanner::fetch_overview(
            self->cm_client_,
            self->pics_,
            &self->pics_cache_,
            ip_req,
            self->logger_,
            req->cancel_flag,
            timeout);

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (self->session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (res.error != RS_OK) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    res.error, 0, RS_FAIL_REASON_NONE, 0, res.detail_code);
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }

        rs_install_plan_t* c_plan = content::InstallSizePlanner::allocate_c_install_plan(res.plan);
        if (!c_plan) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "oom");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }

        if (self->claim_delivery(req)) {
            const rs_result_info_t ok = core::make_ok_result_info();
            self->invoke_callback_guarded([&]() { cb(req_id, &ok, c_plan, ctx); });
        }
        free_install_plan(c_plan);
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::build_install_plan(
    rs_app_id_t app_id,
    rs_platform_t platform,
    std::string branch,
    std::string language,
    std::string architecture,
    bool verify_depot_keys,
    rs_request_id_t* out_req_id,
    rs_install_plan_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb || app_id == RS_APP_ID_INVALID) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    content::InstallPlanRequest ip_req;
    ip_req.app_id = app_id;
    ip_req.platform = platform;
    ip_req.branch = branch.empty() ? std::string("public") : std::move(branch);
    ip_req.language = language.empty() ? std::string("english") : std::move(language);
    ip_req.architecture = architecture.empty() ? std::string("64") : std::move(architecture);
    ip_req.mode = (ip_req.platform == RS_PLATFORM_LINUX ||
                   ip_req.branch != "public" ||
                   core::ascii_tolower(ip_req.language) != "english" ||
                   ip_req.architecture != "64")
        ? content::SelectionMode::Parameterized
        : content::SelectionMode::ReadyDownloadV1;

    std::string invalid_reason;
    if (!content::DepotSelector::validate_request(ip_req, invalid_reason)) {
        return RS_ERR_INVALID_ARG;
    }

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? config_.request_timeout_sec : 30u);

    if (!spawn_worker([self, req, req_id, expected_epoch, ip_req = std::move(ip_req), verify_depot_keys, timeout, cb, ctx]() {
        const auto res = content::InstallSizePlanner::build_install_plan(
            self->cm_client_,
            self->license_list_,
            self->pics_,
            &self->pics_cache_,
            &self->entitlement_cache_,
            expected_epoch,
            ip_req,
            verify_depot_keys,
            self->logger_,
            req->cancel_flag,
            timeout);

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (self->session_epoch_.load(std::memory_order_acquire) != expected_epoch) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (res.error != RS_OK) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    res.error, 0, RS_FAIL_REASON_NONE, 0, res.detail_code);
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }

        rs_install_plan_t* c_plan = content::InstallSizePlanner::allocate_c_install_plan(res.plan);
        if (!c_plan) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "oom");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }

        if (self->claim_delivery(req)) {
            const rs_result_info_t ok = core::make_ok_result_info();
            self->invoke_callback_guarded([&]() { cb(req_id, &ok, c_plan, ctx); });
        }
        free_install_plan(c_plan);
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::set_persona_name(
    std::string display_name,
    rs_request_id_t* out_req_id,
    rs_social_mutation_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb || !social::SocialConfirmation::is_valid_display_name(display_name)) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? config_.request_timeout_sec : 15u);

    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, display_name = std::move(display_name), timeout, cb, ctx]() {
        const auto session_changed = [&] {
            if (self->is_current_online_epoch(expected_epoch, self_steam_id)) return false;
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return true;
        };
        if (session_changed()) return;
        const auto persona = self->friends_.self_persona();
        const auto res = self->social_confirmation_.set_persona_name(
            self->cm_client_,
            display_name,
            persona.display_name,
            persona.persona_state,
            req->cancel_flag,
            timeout);

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (session_changed()) return;

        if (res.error != RS_OK) {
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, nullptr, ctx); });
            }
            return;
        }

        if (res.server_acknowledged) {
            self->friends_.set_self_display_name(display_name);
            self->emit_persona_event();
        }

        rs_social_mutation_result_t c_res{};
        c_res.header = RS_STRUCT_HEADER_INIT(rs_social_mutation_result_t);
        c_res.action = res.action;
        c_res.steam_eresult = res.steam_eresult;
        c_res.target_steam_id = res.target_steam_id;
        c_res.server_acknowledged = res.server_acknowledged;
        c_res.request_sent = res.request_sent;
        c_res.pending = res.pending;
        core::copy_bounded(c_res.status, res.status);

        if (self->claim_delivery(req)) {
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, &c_res, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::friend_action(
    rs_friend_action_t action,
    rs_steam_id_t target_steam_id,
    rs_request_id_t* out_req_id,
    rs_social_mutation_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb ||
        action < RS_FRIEND_ACTION_ADD || action > RS_FRIEND_ACTION_DECLINE_REQUEST ||
        !core::is_valid_individual_steam_id(target_steam_id)) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }
    if (target_steam_id == self_steam_id) {
        return RS_ERR_INVALID_ARG;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? config_.request_timeout_sec : 15u);

    if (!spawn_worker([self, req, req_id, expected_epoch, action, self_steam_id, target_steam_id, timeout, cb, ctx]() {
        const auto session_changed = [&] {
            if (self->is_current_online_epoch(expected_epoch, self_steam_id)) return false;
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return true;
        };
        if (session_changed()) return;
        rs_friend_relationship_t cur_rel = RS_FRIEND_REL_NONE;
        const auto friends = self->friends_.snapshot_friends();
        for (const auto& f : friends) {
            if (f.steam_id == target_steam_id) {
                cur_rel = f.relationship;
                break;
            }
        }

        const auto res = self->social_confirmation_.friend_action(
            self->cm_client_,
            action,
            self_steam_id,
            target_steam_id,
            cur_rel,
            req->cancel_flag,
            timeout);

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (session_changed()) return;

        if (res.error != RS_OK) {
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, nullptr, ctx); });
            }
            return;
        }

        rs_social_mutation_result_t c_res{};
        c_res.header = RS_STRUCT_HEADER_INIT(rs_social_mutation_result_t);
        c_res.action = res.action;
        c_res.steam_eresult = res.steam_eresult;
        c_res.target_steam_id = res.target_steam_id;
        c_res.server_acknowledged = res.server_acknowledged;
        c_res.request_sent = res.request_sent;
        c_res.pending = res.pending;
        core::copy_bounded(c_res.status, res.status);

        if (self->claim_delivery(req)) {
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, &c_res, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::get_privacy(
    rs_request_id_t* out_req_id,
    rs_privacy_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? config_.request_timeout_sec : 15u);

    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, timeout, cb, ctx]() {
        const auto session_changed = [&] {
            if (self->is_current_online_epoch(expected_epoch, self_steam_id)) return false;
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return true;
        };
        if (session_changed()) return;
        const auto res = social::PrivacySettings::fetch_privacy_settings(
            self->cm_client_, self->logger_, req->cancel_flag, timeout);

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (session_changed()) return;
        if (self->claim_delivery(req)) {
            const rs_privacy_settings_t* ptr = (res.error == RS_OK) ? &res.settings : nullptr;
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, ptr, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::get_presence(
    rs_request_id_t* out_req_id,
    rs_presence_details_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? config_.request_timeout_sec : 15u);

    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, timeout, cb, ctx]() {
        const auto session_changed = [&] {
            if (self->is_current_online_epoch(expected_epoch, self_steam_id)) return false;
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return true;
        };
        if (session_changed()) return;
        const auto res = social::PrivacySettings::fetch_presence_details(
            self->cm_client_, self_steam_id, self->logger_, req->cancel_flag, timeout);

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (session_changed()) return;
        if (self->claim_delivery(req)) {
            const rs_presence_details_t* ptr = (res.error == RS_OK) ? &res.details : nullptr;
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, ptr, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::chat_history(
    rs_steam_id_t peer_steam_id,
    rs_request_id_t* out_req_id,
    rs_chat_history_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb || !core::is_valid_individual_steam_id(peer_steam_id)) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }
    if (peer_steam_id == self_steam_id) {
        return RS_ERR_INVALID_ARG;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? config_.request_timeout_sec : 15u);

    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, peer_steam_id, timeout, cb, ctx]() {
        const auto session_changed = [&] {
            if (self->is_current_online_epoch(expected_epoch, self_steam_id)) return false;
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return true;
        };
        if (session_changed()) return;
        const auto res = self->chat_service_.get_recent_messages(
            self->cm_client_,
            self_steam_id,
            peer_steam_id,
            [self](uint64_t sid) { return self->is_confirmed_friend(sid); },
            req->cancel_flag,
            timeout);

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (session_changed()) return;
        if (res.error != RS_OK) {
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, nullptr, ctx); });
            }
            return;
        }

        rs_chat_history_t* c_hist = allocate_chat_history(res);
        if (!c_hist) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "oom");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (self->claim_delivery(req)) {
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, c_hist, ctx); });
        }
        free_chat_history(c_hist);
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::chat_send(
    rs_steam_id_t peer_steam_id,
    std::string message_uuid,
    std::string text,
    rs_request_id_t* out_req_id,
    rs_chat_send_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb ||
        !core::is_valid_individual_steam_id(peer_steam_id) ||
        !social::ChatService::is_valid_message_uuid(message_uuid) ||
        !social::ChatService::is_valid_chat_text(text)) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }
    if (peer_steam_id == self_steam_id) {
        return RS_ERR_INVALID_ARG;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? config_.request_timeout_sec : 15u);

    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, peer_steam_id,
                       message_uuid = std::move(message_uuid), text = std::move(text), timeout, cb, ctx]() {
        const auto session_changed = [&] {
            if (self->is_current_online_epoch(expected_epoch, self_steam_id)) return false;
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return true;
        };
        if (session_changed()) return;
        const auto res = self->chat_service_.send_message(
            self->cm_client_,
            self_steam_id,
            peer_steam_id,
            message_uuid,
            text,
            [self](uint64_t sid) { return self->is_confirmed_friend(sid); },
            req->cancel_flag,
            timeout);

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (session_changed()) return;
        if (res.error != RS_OK) {
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, nullptr, ctx); });
            }
            return;
        }

        rs_chat_send_result_t c_res{};
        c_res.header = RS_STRUCT_HEADER_INIT(rs_chat_send_result_t);
        c_res.server_acknowledged = res.server_acknowledged;
        c_res.recipient_read = res.recipient_read;
        core::copy_bounded(c_res.client_message_id, res.client_message_id);
        c_res.message.friend_steam_id = res.message.friend_steam_id;
        c_res.message.sender_steam_id = res.message.sender_steam_id;
        c_res.message.timestamp_unix = res.message.timestamp_unix;
        c_res.message.ordinal = res.message.ordinal;
        c_res.message.state = res.message.state;
        c_res.message.outgoing = res.message.outgoing;
        core::copy_bounded(c_res.message.message_id, res.message.message_id);
        c_res.message.text = res.message.text.c_str();

        if (self->claim_delivery(req)) {
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, &c_res, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::request_rich_presence(
    rs_steam_id_t peer_steam_id,
    rs_request_id_t* out_req_id,
    rs_status_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb || !core::is_valid_individual_steam_id(peer_steam_id)) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }
    if (peer_steam_id == self_steam_id) {
        return RS_ERR_INVALID_ARG;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, ctx);
    };

    auto self = shared_from_this();
    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, peer_steam_id, cb, ctx]() {
        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, ctx); });
            }
            return;
        }
        if (!self->is_current_online_epoch(expected_epoch, self_steam_id)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, ctx); });
            }
            return;
        }

        bool is_friend = false;
        uint32_t peer_game_app_id = 0;
        const auto friends = self->friends_.snapshot_friends();
        for (const auto& f : friends) {
            if (f.steam_id == peer_steam_id) {
                is_friend = (f.relationship == RS_FRIEND_REL_FRIEND);
                peer_game_app_id = f.game_app_id;
                break;
            }
        }

        const auto res = self->rich_presence_.request_rich_presence(
            self->cm_client_, self_steam_id, peer_steam_id, peer_game_app_id, is_friend);
        if (self->claim_delivery(req)) {
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::get_game_join_state(
    rs_app_id_t app_id,
    rs_request_id_t* out_req_id,
    rs_join_state_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb || app_id == RS_APP_ID_INVALID) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, app_id, cb, ctx]() {
        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (!self->is_current_online_epoch(expected_epoch, self_steam_id)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }

        bool is_playing = false;
        {
            std::lock_guard<std::mutex> lock(self->state_mutex_);
            is_playing = self->has_playing_session_ &&
                         !self->playing_blocked_ &&
                         self->playing_app_id_ == app_id;
        }

        const auto res = self->rich_presence_.get_game_join_state(
            &self->cm_client_, self_steam_id, app_id, is_playing);
        if (self->claim_delivery(req)) {
            const rs_game_join_state_t* ptr = (res.error == RS_OK) ? &res.state : nullptr;
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, ptr, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::invite_to_game(
    rs_steam_id_t peer_steam_id,
    rs_app_id_t app_id,
    rs_request_id_t* out_req_id,
    rs_status_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb ||
        !core::is_valid_individual_steam_id(peer_steam_id) ||
        app_id == RS_APP_ID_INVALID) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }
    if (peer_steam_id == self_steam_id) {
        return RS_ERR_INVALID_ARG;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, ctx);
    };

    auto self = shared_from_this();
    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, peer_steam_id, app_id, cb, ctx]() {
        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, ctx); });
            }
            return;
        }
        if (!self->is_current_online_epoch(expected_epoch, self_steam_id)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, ctx); });
            }
            return;
        }

        bool is_playing = false;
        {
            std::lock_guard<std::mutex> lock(self->state_mutex_);
            is_playing = self->has_playing_session_ &&
                         !self->playing_blocked_ &&
                         self->playing_app_id_ == app_id;
        }
        const std::string connect_str =
            self->rich_presence_.get_connect_string(app_id, self_steam_id).value_or("");
        const bool is_friend = self->is_confirmed_friend(peer_steam_id);

        const auto res = self->game_invites_.send_game_invite(
            self->cm_client_,
            self_steam_id,
            peer_steam_id,
            app_id,
            connect_str,
            is_friend,
            is_playing);
        if (self->claim_delivery(req)) {
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::prepare_join(
    std::string invite_id,
    rs_request_id_t* out_req_id,
    rs_prepare_join_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb || invite_id.empty() || invite_id.size() > 64) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, invite_id = std::move(invite_id), cb, ctx]() {
        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (!self->is_current_online_epoch(expected_epoch, self_steam_id)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }

        const auto res = self->game_invites_.prepare_join(invite_id);
        if (res.error != RS_OK) {
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, nullptr, ctx); });
            }
            return;
        }

        rs_prepare_join_result_t c_res{};
        c_res.header = RS_STRUCT_HEADER_INIT(rs_prepare_join_result_t);
        c_res.invite = res.invite.to_c_struct();
        c_res.requires_explicit_launch = res.requires_explicit_launch;
        c_res.delivered_to_running_game = res.delivered_to_running_game;

        if (self->claim_delivery(req)) {
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, &c_res, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::dismiss_invite(
    std::string invite_id,
    rs_request_id_t* out_req_id,
    rs_status_callback_t cb,
    void* ctx) {
    if (!out_req_id || !cb || invite_id.empty() || invite_id.size() > 64) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, ctx);
    };

    auto self = shared_from_this();
    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, invite_id = std::move(invite_id), cb, ctx]() {
        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, ctx); });
            }
            return;
        }
        if (!self->is_current_online_epoch(expected_epoch, self_steam_id)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, ctx); });
            }
            return;
        }

        const auto res = self->game_invites_.dismiss_invite(invite_id);
        if (self->claim_delivery(req)) {
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::fetch_achievements(
    rs_app_id_t app_id,
    uint32_t offset,
    uint32_t limit,
    bool refresh,
    std::string language,
    rs_request_id_t* out_req_id,
    rs_achievements_callback_t cb,
    void* ctx) {
    const uint32_t effective_limit = (limit == 0) ? achievements::AchievementService::kDefaultLimit : limit;
    if (!out_req_id || !cb || app_id == RS_APP_ID_INVALID ||
        offset > RS_MAX_ACHIEVEMENTS_ITEMS ||
        effective_limit < 1 ||
        effective_limit > achievements::AchievementService::kMaxLimit) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? config_.request_timeout_sec : 15u);
    std::string lang = language.empty() ? std::string("english") : std::move(language);

    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, app_id, offset, effective_limit, refresh,
                       lang = std::move(lang), timeout, cb, ctx]() {
        const auto session_changed = [&] {
            if (self->is_current_online_epoch(expected_epoch, self_steam_id)) return false;
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "disconnected");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return true;
        };
        if (session_changed()) return;
        const auto res = self->achievement_service_.fetch_achievements(
            self->cm_client_,
            self_steam_id,
            app_id,
            offset,
            effective_limit,
            refresh,
            lang,
            req->cancel_flag,
            timeout, {}, [&] { return self->is_current_online_epoch(expected_epoch, self_steam_id); });

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (session_changed()) return;
        if (res.error != RS_OK) {
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, nullptr, ctx); });
            }
            return;
        }

        rs_achievements_page_t* c_page = allocate_achievements_page(res);
        if (!c_page) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "oom");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (self->claim_delivery(req)) {
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, c_page, ctx); });
        }
        free_achievements_page(c_page);
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::cloud_list(
    rs_app_id_t app_id,
    uint32_t offset,
    rs_request_id_t* out_req_id,
    rs_cloud_list_callback_t cb,
    void* ctx,
    rs_steam_id_t expected_account) {
    if (!out_req_id || !cb || app_id == RS_APP_ID_INVALID || offset > cloud::CloudService::kMaxOffset) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }

    if (expected_account != 0 && expected_account != self_steam_id) {
        return RS_ERR_ACCOUNT_MISMATCH;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? config_.request_timeout_sec : 15u);

    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, app_id, offset, timeout, cb, ctx]() {
        const auto session_is_current = [&] {
            return self->is_current_online_epoch(expected_epoch, self_steam_id);
        };
        const auto res = self->cloud_service_.list_files(
            self->cm_client_, self_steam_id, app_id, offset, req->cancel_flag, timeout, {}, session_is_current);

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (!session_is_current()) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "cloud_session_changed");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (res.error != RS_OK) {
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, nullptr, ctx); });
            }
            return;
        }

        rs_cloud_list_result_t* c_list = allocate_cloud_list_result(res);
        if (!c_list) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "oom");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (self->claim_delivery(req)) {
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, c_list, ctx); });
        }
        free_cloud_list_result(c_list);
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::cloud_download(
    rs_app_id_t app_id,
    uint32_t offset,
    std::string name,
    std::string expected_sha1_hex,
    std::string destination_path,
    rs_request_id_t* out_req_id,
    rs_cloud_transfer_callback_t cb,
    void* ctx,
    rs_steam_id_t expected_account) {
    if (!out_req_id || !cb || app_id == RS_APP_ID_INVALID ||
        offset > cloud::CloudService::kMaxOffset ||
        !cloud::CloudService::is_valid_cloud_filename(name) ||
        !cloud::CloudService::is_valid_sha1_hex(expected_sha1_hex) ||
        destination_path.empty()) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }

    if (expected_account != 0 && expected_account != self_steam_id) {
        return RS_ERR_ACCOUNT_MISMATCH;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? config_.request_timeout_sec : 30u);

    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, app_id, offset,
                       name = std::move(name),
                       expected_sha1_hex = std::move(expected_sha1_hex),
                       destination_path = std::move(destination_path),
                       timeout, cb, ctx]() {
        const auto session_is_current = [&] {
            return self->is_current_online_epoch(expected_epoch, self_steam_id);
        };
        cloud::CloudHttpOptions cloud_options;
        cloud_options.session_is_current = session_is_current;
        const auto res = self->cloud_service_.download_file(
            self->cm_client_,
            self->http_client_,
            self_steam_id,
            app_id,
            offset,
            name,
            expected_sha1_hex,
            std::filesystem::path(destination_path),
            req->cancel_flag,
            timeout, {}, {}, cloud_options);

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (!session_is_current()) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "cloud_session_changed");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (res.error != RS_OK) {
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, nullptr, ctx); });
            }
            return;
        }

        rs_cloud_transfer_result_t c_res{};
        c_res.header = RS_STRUCT_HEADER_INIT(rs_cloud_transfer_result_t);
        c_res.app_id = res.app_id;
        c_res.bytes_transferred = res.bytes_transferred;
        c_res.identical_noop = res.identical_noop;
        core::copy_bounded(c_res.new_sha1_hex, res.new_sha1_hex);
        core::copy_bounded(c_res.status, res.status);

        if (self->claim_delivery(req)) {
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, &c_res, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_error_t ProfileSession::cloud_upload(
    rs_app_id_t app_id,
    uint32_t offset,
    std::string name,
    std::string expected_remote_sha1_hex,
    std::string source_path,
    std::string backup_path,
    rs_request_id_t* out_req_id,
    rs_cloud_transfer_callback_t cb,
    void* ctx,
    rs_steam_id_t expected_account) {
    if (!out_req_id || !cb || app_id == RS_APP_ID_INVALID ||
        offset > cloud::CloudService::kMaxOffset ||
        !cloud::CloudService::is_valid_cloud_filename(name) ||
        (!expected_remote_sha1_hex.empty() && !cloud::CloudService::is_valid_sha1_hex(expected_remote_sha1_hex)) ||
        source_path.empty() ||
        backup_path.empty()) {
        return RS_ERR_INVALID_ARG;
    }
    *out_req_id = RS_REQUEST_ID_INVALID;

    uint64_t expected_epoch = 0;
    uint64_t self_steam_id = 0;
    const rs_error_t online_err = require_online_epoch(expected_epoch, self_steam_id);
    if (online_err != RS_OK) {
        return online_err;
    }

    if (expected_account != 0 && expected_account != self_steam_id) {
        return RS_ERR_ACCOUNT_MISMATCH;
    }

    auto req = create_request([](rs_error_t) {});
    const rs_request_id_t req_id = req->id;
    req->deliver_cancelled = [req_id, cb, ctx](rs_error_t err) {
        const rs_result_info_t info = core::make_result_info(err, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
        cb(req_id, &info, nullptr, ctx);
    };

    auto self = shared_from_this();
    const auto timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? config_.request_timeout_sec : 30u);

    if (!spawn_worker([self, req, req_id, expected_epoch, self_steam_id, app_id, offset,
                       name = std::move(name),
                       expected_remote_sha1_hex = std::move(expected_remote_sha1_hex),
                       source_path = std::move(source_path),
                       backup_path = std::move(backup_path),
                       timeout, cb, ctx]() {
        const auto session_is_current = [&] {
            return self->is_current_online_epoch(expected_epoch, self_steam_id);
        };
        cloud::CloudHttpOptions cloud_options;
        cloud_options.session_is_current = session_is_current;
        const auto res = self->cloud_service_.upload_file(
            self->cm_client_,
            self->http_client_,
            self_steam_id,
            app_id,
            offset,
            name,
            expected_remote_sha1_hex,
            std::filesystem::path(source_path),
            std::filesystem::path(backup_path),
            req->cancel_flag,
            timeout, {}, {}, cloud_options);

        if (req->cancel_flag.load(std::memory_order_acquire)) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (!session_is_current()) {
            if (self->claim_delivery(req)) {
                const rs_result_info_t info = core::make_result_info(
                    RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "cloud_session_changed");
                self->invoke_callback_guarded([&]() { cb(req_id, &info, nullptr, ctx); });
            }
            return;
        }
        if (res.error != RS_OK) {
            if (self->claim_delivery(req)) {
                self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, nullptr, ctx); });
            }
            return;
        }

        rs_cloud_transfer_result_t c_res{};
        c_res.header = RS_STRUCT_HEADER_INIT(rs_cloud_transfer_result_t);
        c_res.app_id = res.app_id;
        c_res.bytes_transferred = res.bytes_transferred;
        c_res.identical_noop = res.identical_noop;
        core::copy_bounded(c_res.new_sha1_hex, res.new_sha1_hex);
        core::copy_bounded(c_res.status, res.status);

        if (self->claim_delivery(req)) {
            self->invoke_callback_guarded([&]() { cb(req_id, &res.result_info, &c_res, ctx); });
        }
    })) {
        erase_request(req_id);
        return RS_ERR_NOT_INITIALIZED;
    }

    *out_req_id = req_id;
    return RS_OK;
}

rs_library_snapshot_t* ProfileSession::allocate_library_snapshot(
    const library::LibraryPageModel& page,
    const std::vector<content::PlatformOverview>* size_overviews) {
    auto* snap = static_cast<rs_library_snapshot_t*>(std::calloc(1, sizeof(rs_library_snapshot_t)));
    if (!snap) {
        return nullptr;
    }
    snap->header = RS_STRUCT_HEADER_INIT(rs_library_snapshot_t);
    snap->total_games = page.total_games;
    snap->page_index = page.page_index;
    snap->game_count = static_cast<uint32_t>(page.games.size());
    snap->is_final_page = page.is_final_page;
    snap->license_membership_complete = page.license_membership_complete;

    if (!page.games.empty()) {
        snap->games = static_cast<rs_library_game_t*>(
            std::calloc(page.games.size(), sizeof(rs_library_game_t)));
        if (!snap->games) {
            free_library_snapshot(snap);
            return nullptr;
        }
        for (size_t i = 0; i < page.games.size(); ++i) {
            const auto& src = page.games[i];
            auto& dst = snap->games[i];
            dst.app_id = src.app_id;
            dst.library_kind = src.library_kind;
            dst.platforms_mask = src.platforms_mask;
            dst.last_played_unix = src.last_played_unix;
            dst.playtime_minutes = src.playtime_minutes;
            dst.license_package_member = src.license_package_member;
            dst.license_membership_complete = src.license_membership_complete;
            dst.owned_game_list_available = src.owned_game_list_available;
            dst.owned_game_listed = src.owned_game_listed;
            dst.content_info_unavailable = src.content_info_unavailable;
            dst.description_unavailable = src.description_unavailable;
            dst.artwork_fallbacks_unverified = src.artwork_fallbacks_unverified;

            dst.title = dup_optional_cstr(src.title);
            dst.short_description = dup_optional_cstr(src.short_description);
            dst.description = dup_optional_cstr(src.description);
            dst.release_date = dup_optional_cstr(src.release_date);
            dst.store_url = dup_optional_cstr(src.store_url);
            dst.icon_url = dup_optional_cstr(src.icon_url);
            dst.capsule_url = dup_optional_cstr(src.capsule_url);
            dst.hero_url = dup_optional_cstr(src.hero_url);
            dst.banner_url = dup_optional_cstr(src.banner_url);
            dst.content_type = dup_optional_cstr(src.content_type);
            dst.classification_source = dup_optional_cstr(src.classification_source);
            dst.membership_source = dup_optional_cstr(src.membership_source);

            if (!src.developers.empty()) {
                dst.developers = static_cast<const char**>(
                    std::calloc(src.developers.size(), sizeof(const char*)));
                if (dst.developers) {
                    dst.developer_count = static_cast<uint32_t>(src.developers.size());
                    for (size_t k = 0; k < src.developers.size(); ++k) {
                        dst.developers[k] = dup_cstr(src.developers[k]);
                    }
                }
            }
            if (!src.publishers.empty()) {
                dst.publishers = static_cast<const char**>(
                    std::calloc(src.publishers.size(), sizeof(const char*)));
                if (dst.publishers) {
                    dst.publisher_count = static_cast<uint32_t>(src.publishers.size());
                    for (size_t k = 0; k < src.publishers.size(); ++k) {
                        dst.publishers[k] = dup_cstr(src.publishers[k]);
                    }
                }
            }
            if (!src.launch_entries.empty()) {
                dst.launch_entries = static_cast<rs_launch_entry_t*>(
                    std::calloc(src.launch_entries.size(), sizeof(rs_launch_entry_t)));
                if (dst.launch_entries) {
                    dst.launch_count = static_cast<uint32_t>(src.launch_entries.size());
                    for (size_t k = 0; k < src.launch_entries.size(); ++k) {
                        dst.launch_entries[k].executable = dup_optional_cstr(src.launch_entries[k].executable);
                        dst.launch_entries[k].arguments = dup_optional_cstr(src.launch_entries[k].arguments);
                        dst.launch_entries[k].working_dir = dup_optional_cstr(src.launch_entries[k].working_dir);
                        dst.launch_entries[k].launch_type = dup_optional_cstr(src.launch_entries[k].launch_type);
                        dst.launch_entries[k].description = dup_optional_cstr(src.launch_entries[k].description);
                        dst.launch_entries[k].os_list = dup_optional_cstr(src.launch_entries[k].os_list);
                        dst.launch_entries[k].os_arch = dup_optional_cstr(src.launch_entries[k].os_arch);
                    }
                }
            }
            if (size_overviews && i < size_overviews->size()) {
                const auto& ov = (*size_overviews)[i];
                dst.windows_size_overview = content::InstallSizePlanner::allocate_c_install_plan(ov.windows);
                dst.macos_size_overview = content::InstallSizePlanner::allocate_c_install_plan(ov.macos);
            }
        }
    }

    return snap;
}

rs_friends_snapshot_t* ProfileSession::allocate_friends_snapshot(
    const std::vector<social::FriendRecord>& friends,
    uint32_t total_count,
    uint32_t offset,
    uint32_t next_offset,
    bool has_more) {
    auto* snap = static_cast<rs_friends_snapshot_t*>(std::calloc(1, sizeof(rs_friends_snapshot_t)));
    if (!snap) {
        return nullptr;
    }
    snap->header = RS_STRUCT_HEADER_INIT(rs_friends_snapshot_t);
    snap->total_count = total_count;
    snap->offset = offset;
    snap->next_offset = next_offset;
    snap->has_more = has_more;
    snap->count = static_cast<uint32_t>(friends.size());
    if (!friends.empty()) {
        snap->friends = static_cast<rs_friend_info_t*>(
            std::calloc(friends.size(), sizeof(rs_friend_info_t)));
        if (!snap->friends) {
            free_friends_snapshot(snap);
            return nullptr;
        }
        for (size_t i = 0; i < friends.size(); ++i) {
            snap->friends[i] = to_c_friend(friends[i]);
        }
    }
    return snap;
}

void ProfileSession::free_install_plan(rs_install_plan_t* plan) noexcept {
    if (!plan) {
        return;
    }
    std::free(plan->depots);
    if (plan->launch_entries) {
        for (uint32_t i = 0; i < plan->launch_count; ++i) {
            auto& le = plan->launch_entries[i];
            std::free(const_cast<char*>(le.executable));
            std::free(const_cast<char*>(le.arguments));
            std::free(const_cast<char*>(le.working_dir));
            std::free(const_cast<char*>(le.launch_type));
            std::free(const_cast<char*>(le.description));
            std::free(const_cast<char*>(le.os_list));
            std::free(const_cast<char*>(le.os_arch));
        }
        std::free(plan->launch_entries);
    }
    std::free(plan);
}

void ProfileSession::free_library_snapshot(rs_library_snapshot_t* snapshot) noexcept {
    if (!snapshot) {
        return;
    }
    if (snapshot->games) {
        for (uint32_t i = 0; i < snapshot->game_count; ++i) {
            auto& g = snapshot->games[i];
            std::free(const_cast<char*>(g.title));
            std::free(const_cast<char*>(g.short_description));
            std::free(const_cast<char*>(g.description));
            std::free(const_cast<char*>(g.release_date));
            std::free(const_cast<char*>(g.store_url));
            std::free(const_cast<char*>(g.icon_url));
            std::free(const_cast<char*>(g.capsule_url));
            std::free(const_cast<char*>(g.hero_url));
            std::free(const_cast<char*>(g.banner_url));
            std::free(const_cast<char*>(g.content_type));
            std::free(const_cast<char*>(g.classification_source));
            std::free(const_cast<char*>(g.membership_source));

            if (g.developers) {
                for (uint32_t k = 0; k < g.developer_count; ++k) {
                    std::free(const_cast<char*>(g.developers[k]));
                }
                std::free(g.developers);
            }
            if (g.publishers) {
                for (uint32_t k = 0; k < g.publisher_count; ++k) {
                    std::free(const_cast<char*>(g.publishers[k]));
                }
                std::free(g.publishers);
            }
            if (g.launch_entries) {
                for (uint32_t k = 0; k < g.launch_count; ++k) {
                    auto& le = g.launch_entries[k];
                    std::free(const_cast<char*>(le.executable));
                    std::free(const_cast<char*>(le.arguments));
                    std::free(const_cast<char*>(le.working_dir));
                    std::free(const_cast<char*>(le.launch_type));
                    std::free(const_cast<char*>(le.description));
                    std::free(const_cast<char*>(le.os_list));
                    std::free(const_cast<char*>(le.os_arch));
                }
                std::free(g.launch_entries);
            }
            free_install_plan(g.windows_size_overview);
            free_install_plan(g.macos_size_overview);
        }
        std::free(snapshot->games);
    }
    std::free(snapshot);
}

void ProfileSession::free_friends_snapshot(rs_friends_snapshot_t* snapshot) noexcept {
    if (!snapshot) {
        return;
    }
    std::free(snapshot->friends);
    std::free(snapshot);
}

rs_catalog_details_t* ProfileSession::allocate_catalog_details(
    const library::CatalogDetailsModel& model) {
    auto* details = static_cast<rs_catalog_details_t*>(std::calloc(1, sizeof(rs_catalog_details_t)));
    if (!details) {
        return nullptr;
    }
    details->header = RS_STRUCT_HEADER_INIT(rs_catalog_details_t);
    details->app_id = model.app_id;
    details->library_kind = model.library_kind;
    details->platforms_mask = model.platforms_mask;
    details->achievements_count = model.achievements_count;
    details->windows_min_storage_bytes = model.windows_min_storage_bytes;
    details->macos_min_storage_bytes = model.macos_min_storage_bytes;
    details->metadata_complete = model.metadata_complete;
    details->content_info_unavailable = model.content_info_unavailable;
    details->description_unavailable = model.description_unavailable;
    details->client_cache_bypassed = model.client_cache_bypassed;

    details->title = dup_optional_cstr(model.title);
    details->short_description = dup_optional_cstr(model.short_description);
    details->description = dup_optional_cstr(model.description);
    details->supported_languages = dup_optional_cstr(model.supported_languages);
    details->release_date = dup_optional_cstr(model.release_date);
    details->store_url = dup_optional_cstr(model.store_url);
    details->icon_url = dup_optional_cstr(model.icon_url);
    details->capsule_url = dup_optional_cstr(model.capsule_url);
    details->hero_url = dup_optional_cstr(model.hero_url);
    details->banner_url = dup_optional_cstr(model.banner_url);
    details->content_type = dup_optional_cstr(model.content_type);

    auto alloc_str_arr = [](const std::vector<std::string>& src, const char**& dst, uint32_t& count) -> bool {
        if (src.empty()) {
            return true;
        }
        dst = static_cast<const char**>(std::calloc(src.size(), sizeof(const char*)));
        if (!dst) {
            return false;
        }
        count = static_cast<uint32_t>(src.size());
        for (size_t i = 0; i < src.size(); ++i) {
            dst[i] = dup_cstr(src[i]);
            if (!dst[i]) {
                return false;
            }
        }
        return true;
    };

    if (!alloc_str_arr(model.developers, details->developers, details->developer_count) ||
        !alloc_str_arr(model.publishers, details->publishers, details->publisher_count) ||
        !alloc_str_arr(model.genres, details->genres, details->genre_count) ||
        !alloc_str_arr(model.categories, details->categories, details->category_count)) {
        free_catalog_details(details);
        return nullptr;
    }

    return details;
}

rs_chat_history_t* ProfileSession::allocate_chat_history(const social::ChatHistoryResult& res) {
    auto* hist = static_cast<rs_chat_history_t*>(std::calloc(1, sizeof(rs_chat_history_t)));
    if (!hist) {
        return nullptr;
    }
    hist->header = RS_STRUCT_HEADER_INIT(rs_chat_history_t);
    hist->peer_steam_id = res.peer_steam_id;
    hist->has_more = res.has_more;
    hist->count = static_cast<uint32_t>(res.messages.size());
    if (!res.messages.empty()) {
        hist->messages = static_cast<rs_chat_message_t*>(
            std::calloc(res.messages.size(), sizeof(rs_chat_message_t)));
        if (!hist->messages) {
            free_chat_history(hist);
            return nullptr;
        }
        for (size_t i = 0; i < res.messages.size(); ++i) {
            const auto& src = res.messages[i];
            auto& dst = hist->messages[i];
            dst.friend_steam_id = src.friend_steam_id;
            dst.sender_steam_id = src.sender_steam_id;
            dst.timestamp_unix = src.timestamp_unix;
            dst.ordinal = src.ordinal;
            dst.state = src.state;
            dst.outgoing = src.outgoing;
            core::copy_bounded(dst.message_id, src.message_id);
            dst.text = dup_cstr(src.text);
            if (!dst.text) {
                free_chat_history(hist);
                return nullptr;
            }
        }
    }
    return hist;
}

rs_achievements_page_t* ProfileSession::allocate_achievements_page(
    const achievements::AchievementsPageResult& res) {
    auto* page = static_cast<rs_achievements_page_t*>(std::calloc(1, sizeof(rs_achievements_page_t)));
    if (!page) {
        return nullptr;
    }
    page->header = RS_STRUCT_HEADER_INIT(rs_achievements_page_t);
    page->app_id = res.app_id;
    page->schema_hash = res.schema_hash;
    page->schema_version = res.schema_version;
    page->total = res.total;
    page->unlocked = res.unlocked;
    page->offset = res.offset;
    page->count = static_cast<uint32_t>(res.achievements.size());
    page->has_more = res.has_more;
    page->schema_matches_state = res.schema_matches_state;
    page->personal_state_complete = res.personal_state_complete;
    page->read_only = res.read_only;
    core::copy_bounded(page->language, res.language);

    if (!res.achievements.empty()) {
        page->achievements = static_cast<rs_achievement_item_t*>(
            std::calloc(res.achievements.size(), sizeof(rs_achievement_item_t)));
        if (!page->achievements) {
            free_achievements_page(page);
            return nullptr;
        }
        for (size_t i = 0; i < res.achievements.size(); ++i) {
            const auto& src = res.achievements[i];
            auto& dst = page->achievements[i];
            dst.key = src.key;
            dst.unlocked_at_unix = src.unlocked_at_unix;
            dst.progress = src.progress;
            dst.hidden = src.hidden;
            dst.state_known = src.state_known;
            dst.unlocked = src.unlocked;
            dst.has_unlocked_at = src.has_unlocked_at;
            dst.has_progress = src.has_progress;
            dst.internal_name = dup_cstr(src.internal_name);
            dst.name = dup_cstr(src.name);
            dst.description = dup_cstr(src.description);
            dst.icon_url = dup_optional_cstr(src.icon_url);
            dst.locked_icon_url = dup_optional_cstr(src.locked_icon_url);
            if (!dst.internal_name || !dst.name || !dst.description) {
                free_achievements_page(page);
                return nullptr;
            }
        }
    }
    return page;
}

rs_cloud_list_result_t* ProfileSession::allocate_cloud_list_result(
    const cloud::CloudListResult& res) {
    auto* list = static_cast<rs_cloud_list_result_t*>(std::calloc(1, sizeof(rs_cloud_list_result_t)));
    if (!list) {
        return nullptr;
    }
    list->header = RS_STRUCT_HEADER_INIT(rs_cloud_list_result_t);
    list->app_id = res.app_id;
    list->offset = res.offset;
    list->next_offset = res.next_offset;
    list->has_more = res.has_more;
    list->count = static_cast<uint32_t>(res.files.size());
    if (!res.files.empty()) {
        list->files = static_cast<rs_cloud_file_info_t*>(
            std::calloc(res.files.size(), sizeof(rs_cloud_file_info_t)));
        if (!list->files) {
            free_cloud_list_result(list);
            return nullptr;
        }
        for (size_t i = 0; i < res.files.size(); ++i) {
            const auto& src = res.files[i];
            auto& dst = list->files[i];
            dst.size_bytes = src.size_bytes;
            dst.modified_unix = src.modified_unix;
            dst.name = dup_cstr(src.name);
            core::copy_bounded(dst.sha1_hex, src.sha1_hex);
            if (!dst.name) {
                free_cloud_list_result(list);
                return nullptr;
            }
        }
    }
    return list;
}

void ProfileSession::free_catalog_details(rs_catalog_details_t* details) noexcept {
    if (!details) {
        return;
    }
    std::free(const_cast<char*>(details->title));
    std::free(const_cast<char*>(details->short_description));
    std::free(const_cast<char*>(details->description));
    std::free(const_cast<char*>(details->supported_languages));
    std::free(const_cast<char*>(details->release_date));
    std::free(const_cast<char*>(details->store_url));
    std::free(const_cast<char*>(details->icon_url));
    std::free(const_cast<char*>(details->capsule_url));
    std::free(const_cast<char*>(details->hero_url));
    std::free(const_cast<char*>(details->banner_url));
    std::free(const_cast<char*>(details->content_type));

    auto free_str_arr = [](const char** arr, uint32_t count) {
        if (!arr) return;
        for (uint32_t i = 0; i < count; ++i) {
            std::free(const_cast<char*>(arr[i]));
        }
        std::free(arr);
    };
    free_str_arr(details->developers, details->developer_count);
    free_str_arr(details->publishers, details->publisher_count);
    free_str_arr(details->genres, details->genre_count);
    free_str_arr(details->categories, details->category_count);
    std::free(details);
}

void ProfileSession::free_chat_history(rs_chat_history_t* history) noexcept {
    if (!history) {
        return;
    }
    if (history->messages) {
        for (uint32_t i = 0; i < history->count; ++i) {
            std::free(const_cast<char*>(history->messages[i].text));
        }
        std::free(history->messages);
    }
    std::free(history);
}

void ProfileSession::free_achievements_page(rs_achievements_page_t* page) noexcept {
    if (!page) {
        return;
    }
    if (page->achievements) {
        for (uint32_t i = 0; i < page->count; ++i) {
            auto& item = page->achievements[i];
            std::free(const_cast<char*>(item.internal_name));
            std::free(const_cast<char*>(item.name));
            std::free(const_cast<char*>(item.description));
            std::free(const_cast<char*>(item.icon_url));
            std::free(const_cast<char*>(item.locked_icon_url));
        }
        std::free(page->achievements);
    }
    std::free(page);
}

void ProfileSession::free_cloud_list_result(rs_cloud_list_result_t* list_result) noexcept {
    if (!list_result) {
        return;
    }
    if (list_result->files) {
        for (uint32_t i = 0; i < list_result->count; ++i) {
            std::free(const_cast<char*>(list_result->files[i].name));
        }
        std::free(list_result->files);
    }
    std::free(list_result);
}

void ProfileSession::free_session_snapshot(rs_session_snapshot_t* snapshot) noexcept {
    if (!snapshot) {
        return;
    }
    std::free(snapshot->friends);
    std::free(snapshot->invites);
    std::free(snapshot);
}

} // namespace readysteam::session
