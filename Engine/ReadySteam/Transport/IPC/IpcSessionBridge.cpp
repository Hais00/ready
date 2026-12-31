// SPDX-License-Identifier: GPL-3.0-only
#include "IPC/IpcSessionBridge.hpp"
#include "IPC/IpcSessionCodec.hpp"
#include "IPC/IpcCoreOperations.hpp"
#include "IPC/IpcStoreOperations.hpp"

#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"

#include <openssl/crypto.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <future>
#include <limits>
#include <utility>
#include <vector>

#if defined(_WIN32)
#  include <process.h>
#else
#  include <unistd.h>
#endif

namespace readysteam::transport::ipc {

namespace {

constexpr uint32_t kIpcWireCodecVersion = 1;
constexpr uint32_t kIpcFeatureEnvelope = 0x52534631; // RSF1
constexpr uint32_t kIpcFeatureCore = 1u << 0;
constexpr uint32_t kIpcFeatureStore = 1u << 1;
constexpr uint32_t kIpcFeatureLibraryStream = 1u << 2;
constexpr uint32_t kIpcFeatures = kIpcFeatureCore | kIpcFeatureStore | kIpcFeatureLibraryStream;

constexpr uint32_t kMaxIpcItems = 25000;

uint64_t current_process_id() noexcept {
#if defined(_WIN32)
    return static_cast<uint64_t>(::_getpid());
#else
    return static_cast<uint64_t>(::getpid());
#endif
}

void write_account(BinaryWriter& w, const rs_account_info_t& a) {
    w.write_u64(a.steam_id);
    w.write_u32(a.persona_state);
    w.write_cstr(a.account_name);
    w.write_cstr(a.display_name);
}

bool read_account(BinaryReader& r, rs_account_info_t& a) {
    std::memset(&a, 0, sizeof(a));
    return r.read_u64(a.steam_id) &&
           r.read_u32(a.persona_state) &&
           r.read_fixed_cstr(a.account_name) &&
           r.read_fixed_cstr(a.display_name);
}

void write_friend(BinaryWriter& w, const rs_friend_info_t& f) {
    w.write_u64(f.steam_id);
    w.write_u32(f.persona_state);
    w.write_u32(f.relationship);
    w.write_u32(f.game_app_id);
    w.write_cstr(f.display_name);
    w.write_cstr(f.game_name);
    w.write_cstr(f.avatar_hash);
}

bool read_friend(BinaryReader& r, rs_friend_info_t& f) {
    std::memset(&f, 0, sizeof(f));
    return r.read_u64(f.steam_id) &&
           r.read_u32(f.persona_state) &&
           r.read_u32(f.relationship) &&
           r.read_u32(f.game_app_id) &&
           r.read_fixed_cstr(f.display_name) &&
           r.read_fixed_cstr(f.game_name) &&
           r.read_fixed_cstr(f.avatar_hash);
}

void write_invite(BinaryWriter& w, const rs_game_invite_t& inv) {
    w.write_cstr(inv.invite_id);
    w.write_u64(inv.friend_steam_id);
    w.write_u32(inv.app_id);
    w.write_u32(inv.kind);
    w.write_i64(inv.received_at_unix);
    w.write_u64(inv.lobby_id);
    w.write_cstr(inv.connect_string);
}

bool read_invite(BinaryReader& r, rs_game_invite_t& inv) {
    std::memset(&inv, 0, sizeof(inv));
    return r.read_fixed_cstr(inv.invite_id) &&
           r.read_u64(inv.friend_steam_id) &&
           r.read_u32(inv.app_id) &&
           r.read_u32(inv.kind) &&
           r.read_i64(inv.received_at_unix) &&
           r.read_u64(inv.lobby_id) &&
           r.read_fixed_cstr(inv.connect_string);
}

std::vector<uint8_t> encode_auth_outcome(const rs_account_info_t* account, const bool* already_online) {
    BinaryWriter w;
    w.write_bool(account != nullptr);
    if (account) {
        write_account(w, *account);
    }
    if (already_online) {
        w.write_bool(*already_online);
    }
    return w.take();
}

bool decode_auth_outcome(
    std::span<const uint8_t> payload,
    bool& out_has_account,
    rs_account_info_t& out_account,
    bool* out_already_online) {
    BinaryReader r(payload);
    if (!r.read_bool(out_has_account)) return false;
    if (out_has_account) {
        if (!read_account(r, out_account)) return false;
    } else {
        std::memset(&out_account, 0, sizeof(out_account));
    }
    if (out_already_online) {
        if (!r.read_bool(*out_already_online)) return false;
    }
    return r.at_end();
}

std::vector<uint8_t> encode_session_snapshot(const rs_session_snapshot_t& snap) {
    BinaryWriter w;
    w.write_u32(snap.connection_state);
    w.write_u32(snap.result_context);
    w.write_u32(snap.last_steam_eresult);
    w.write_u64(snap.session_epoch);
    w.write_f64(snap.retry_after_sec);
    w.write_bool(snap.has_account);
    w.write_bool(snap.has_playing_session);
    w.write_bool(snap.backend_session_ready);
    w.write_cstr(snap.reason);
    if (snap.has_account) {
        write_account(w, snap.account);
    }
    if (snap.has_playing_session) {
        w.write_bool(snap.playing_session.playing_blocked);
        w.write_u32(snap.playing_session.playing_app_id);
    }
    const uint32_t fc = snap.friends ? std::min<uint32_t>(snap.friend_count, kMaxIpcItems) : 0u;
    w.write_u32(fc);
    for (uint32_t i = 0; i < fc; ++i) {
        write_friend(w, snap.friends[i]);
    }
    const uint32_t ic = snap.invites ? std::min<uint32_t>(snap.invite_count, kMaxIpcItems) : 0u;
    w.write_u32(ic);
    for (uint32_t i = 0; i < ic; ++i) {
        write_invite(w, snap.invites[i]);
    }
    return w.take();
}

rs_session_snapshot_t* decode_session_snapshot(std::span<const uint8_t> payload) {
    BinaryReader r(payload);
    auto* snap = static_cast<rs_session_snapshot_t*>(std::calloc(1, sizeof(rs_session_snapshot_t)));
    if (!snap) return nullptr;
    snap->header = RS_STRUCT_HEADER_INIT(rs_session_snapshot_t);

    bool ok =
        r.read_u32(snap->connection_state) &&
        r.read_u32(snap->result_context) &&
        r.read_u32(snap->last_steam_eresult) &&
        r.read_u64(snap->session_epoch) &&
        r.read_f64(snap->retry_after_sec) &&
        r.read_bool(snap->has_account) &&
        r.read_bool(snap->has_playing_session) &&
        r.read_bool(snap->backend_session_ready) &&
        r.read_fixed_cstr(snap->reason);
    if (ok && snap->has_account) {
        ok = read_account(r, snap->account);
    }
    if (ok && snap->has_playing_session) {
        ok = r.read_bool(snap->playing_session.playing_blocked) &&
             r.read_u32(snap->playing_session.playing_app_id);
    }

    uint32_t fc = 0;
    if (ok) ok = r.read_u32(fc) && fc <= kMaxIpcItems;
    if (ok && fc > 0) {
        snap->friends = static_cast<rs_friend_info_t*>(std::calloc(fc, sizeof(rs_friend_info_t)));
        if (!snap->friends) {
            session::ProfileSession::free_session_snapshot(snap);
            return nullptr;
        }
        snap->friend_count = fc;
        for (uint32_t i = 0; i < fc; ++i) {
            if (!read_friend(r, snap->friends[i])) {
                ok = false;
                break;
            }
        }
    }

    uint32_t ic = 0;
    if (ok) ok = r.read_u32(ic) && ic <= kMaxIpcItems;
    if (ok && ic > 0) {
        snap->invites = static_cast<rs_game_invite_t*>(std::calloc(ic, sizeof(rs_game_invite_t)));
        if (!snap->invites) {
            session::ProfileSession::free_session_snapshot(snap);
            return nullptr;
        }
        snap->invite_count = ic;
        for (uint32_t i = 0; i < ic; ++i) {
            if (!read_invite(r, snap->invites[i])) {
                ok = false;
                break;
            }
        }
    }

    if (!ok || !r.at_end()) {
        session::ProfileSession::free_session_snapshot(snap);
        return nullptr;
    }
    return snap;
}

std::vector<uint8_t> encode_friends_snapshot(const rs_friends_snapshot_t& snap) {
    BinaryWriter w;
    w.write_u32(snap.total_count);
    w.write_u32(snap.offset);
    w.write_u32(snap.next_offset);
    w.write_bool(snap.has_more);
    const uint32_t count = snap.friends ? std::min<uint32_t>(snap.count, kMaxIpcItems) : 0u;
    w.write_u32(count);
    for (uint32_t i = 0; i < count; ++i) {
        write_friend(w, snap.friends[i]);
    }
    return w.take();
}

rs_friends_snapshot_t* decode_friends_snapshot(std::span<const uint8_t> payload) {
    BinaryReader r(payload);
    uint32_t total = 0, offset = 0, next_off = 0, count = 0;
    bool has_more = false;
    if (!r.read_u32(total) || !r.read_u32(offset) || !r.read_u32(next_off) ||
        !r.read_bool(has_more) || !r.read_u32(count) || count > kMaxIpcItems) {
        return nullptr;
    }
    std::vector<social::FriendRecord> records;
    records.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        rs_friend_info_t cf{};
        if (!read_friend(r, cf)) return nullptr;
        social::FriendRecord rec;
        rec.steam_id = cf.steam_id;
        rec.persona_state = cf.persona_state;
        rec.relationship = cf.relationship;
        rec.game_app_id = cf.game_app_id;
        rec.display_name = cf.display_name;
        rec.game_name = cf.game_name;
        rec.avatar_hash = cf.avatar_hash;
        records.push_back(std::move(rec));
    }
    if (!r.at_end()) return nullptr;
    return session::ProfileSession::allocate_friends_snapshot(records, total, offset, next_off, has_more);
}

std::vector<uint8_t> encode_library_snapshot(const rs_library_snapshot_t& snap, bool full = false) {
    BinaryWriter w;
    w.write_u32(snap.total_games);
    w.write_u32(snap.page_index);
    w.write_bool(snap.is_final_page);
    w.write_bool(snap.license_membership_complete);
    const uint32_t count = snap.games ? std::min<uint32_t>(snap.game_count, kMaxIpcItems) : 0u;
    w.write_u32(count);
    for (uint32_t i = 0; i < count; ++i) {
        const auto& g = snap.games[i];
        w.write_u32(g.app_id);
        w.write_u32(g.library_kind);
        w.write_u32(g.platforms_mask);
        w.write_u32(g.last_played_unix);
        w.write_u32(g.playtime_minutes);
        w.write_bool(g.license_package_member);
        w.write_bool(g.license_membership_complete);
        w.write_bool(g.owned_game_list_available);
        w.write_bool(g.owned_game_listed);
        w.write_bool(g.content_info_unavailable);
        w.write_bool(g.description_unavailable);
        w.write_bool(g.artwork_fallbacks_unverified);
        w.write_cstr(g.title);
        w.write_cstr(g.short_description);
        w.write_cstr(g.description);
        w.write_cstr(g.release_date);
        w.write_cstr(g.store_url);
        w.write_cstr(g.icon_url);
        w.write_cstr(g.capsule_url);
        w.write_cstr(g.hero_url);
        w.write_cstr(g.banner_url);
        w.write_cstr(g.content_type);
        w.write_cstr(g.classification_source);
        w.write_cstr(g.membership_source);

        const uint32_t dc = g.developers ? std::min<uint32_t>(g.developer_count, 256u) : 0u;
        w.write_u32(dc);
        for (uint32_t d = 0; d < dc; ++d) w.write_cstr(g.developers[d]);

        const uint32_t pc = g.publishers ? std::min<uint32_t>(g.publisher_count, 256u) : 0u;
        w.write_u32(pc);
        for (uint32_t p = 0; p < pc; ++p) w.write_cstr(g.publishers[p]);

        const uint32_t lc = g.launch_entries ? std::min<uint32_t>(g.launch_count, 256u) : 0u;
        w.write_u32(lc);
        for (uint32_t l = 0; l < lc; ++l) {
            const auto& le = g.launch_entries[l];
            w.write_cstr(le.executable);
            w.write_cstr(le.arguments);
            w.write_cstr(le.working_dir);
            w.write_cstr(le.launch_type);
            w.write_cstr(le.description);
            w.write_cstr(le.os_list);
            w.write_cstr(le.os_arch);
        }
        if (full) {
            for (const auto* plan : {g.windows_size_overview, g.macos_size_overview}) {
                w.write_bool(plan != nullptr);
                if (plan && !encode_install_plan(w, *plan)) return {};
            }
        }
        if (w.data().size() > kIpcMaxPayloadBytes) return {};
    }
    return w.take();
}

using GamePlans = std::array<std::unique_ptr<WireInstallPlan>, 2>;

rs_library_snapshot_t* decode_library_snapshot(
    std::span<const uint8_t> payload, std::vector<GamePlans>* plans = nullptr) {
    BinaryReader r(payload);
    library::LibraryPageModel page;
    uint32_t count = 0;
    if (!r.read_u32(page.total_games) ||
        !r.read_u32(page.page_index) ||
        !r.read_bool(page.is_final_page) ||
        !r.read_bool(page.license_membership_complete) ||
        !r.read_u32(count) || count > kMaxIpcItems || count > page.total_games ||
        page.total_games > kMaxIpcItems) {
        return nullptr;
    }
    page.games.reserve(count);
    if (plans) plans->resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        library::LibraryGameModel g;
        if (!r.read_u32(g.app_id) ||
            !r.read_u32(g.library_kind) ||
            !r.read_u32(g.platforms_mask) ||
            !r.read_u32(g.last_played_unix) ||
            !r.read_u32(g.playtime_minutes) ||
            !r.read_bool(g.license_package_member) ||
            !r.read_bool(g.license_membership_complete) ||
            !r.read_bool(g.owned_game_list_available) ||
            !r.read_bool(g.owned_game_listed) ||
            !r.read_bool(g.content_info_unavailable) ||
            !r.read_bool(g.description_unavailable) ||
            !r.read_bool(g.artwork_fallbacks_unverified) ||
            !r.read_str(g.title) ||
            !r.read_str(g.short_description) ||
            !r.read_str(g.description) ||
            !r.read_str(g.release_date) ||
            !r.read_str(g.store_url) ||
            !r.read_str(g.icon_url) ||
            !r.read_str(g.capsule_url) ||
            !r.read_str(g.hero_url) ||
            !r.read_str(g.banner_url) ||
            !r.read_str(g.content_type) ||
            !r.read_str(g.classification_source) ||
            !r.read_str(g.membership_source)) {
            return nullptr;
        }
        uint32_t dc = 0, pc = 0, lc = 0;
        if (!r.read_u32(dc) || dc > 256u) return nullptr;
        g.developers.resize(dc);
        for (uint32_t d = 0; d < dc; ++d) {
            if (!r.read_str(g.developers[d])) return nullptr;
        }
        if (!r.read_u32(pc) || pc > 256u) return nullptr;
        g.publishers.resize(pc);
        for (uint32_t p = 0; p < pc; ++p) {
            if (!r.read_str(g.publishers[p])) return nullptr;
        }
        if (!r.read_u32(lc) || lc > 256u) return nullptr;
        g.launch_entries.resize(lc);
        for (uint32_t l = 0; l < lc; ++l) {
            auto& le = g.launch_entries[l];
            if (!r.read_str(le.executable) ||
                !r.read_str(le.arguments) ||
                !r.read_str(le.working_dir) ||
                !r.read_str(le.launch_type) ||
                !r.read_str(le.description) ||
                !r.read_str(le.os_list) ||
                !r.read_str(le.os_arch)) {
                return nullptr;
            }
        }
        if (plans) {
            for (auto& plan : (*plans)[i]) {
                bool present = false;
                if (!r.read_bool(present)) return nullptr;
                if (present) {
                    plan = std::make_unique<WireInstallPlan>();
                    if (!decode_install_plan(r, *plan) || plan->result.app_id != g.app_id) return nullptr;
                }
            }
        }
        page.games.push_back(std::move(g));
    }
    if (!r.at_end()) return nullptr;
    auto* snapshot = session::ProfileSession::allocate_library_snapshot(page, nullptr);
    if (snapshot && plans) {
        for (uint32_t i = 0; i < snapshot->game_count; ++i) {
            auto& game = snapshot->games[i];
            if (const auto& win = (*plans)[i][0]) game.windows_size_overview = &win->result;
            if (const auto& mac = (*plans)[i][1]) game.macos_size_overview = &mac->result;
        }
    }
    return snapshot;
}

std::vector<uint8_t> encode_event(const rs_event_t& ev, bool allow_credentials) {
    BinaryWriter w;
    w.write_u32(ev.kind);
    w.write_u64(ev.sequence);
    w.write_u64(ev.session_epoch);

    switch (ev.kind) {
        case RS_EVENT_STATE:
            w.write_u32(ev.data.state.state);
            w.write_u32(ev.data.state.result_context);
            w.write_u32(ev.data.state.steam_eresult);
            w.write_bool(ev.data.state.invalidate_credentials);
            w.write_f64(ev.data.state.retry_after_sec);
            w.write_cstr(ev.data.state.reason);
            break;
        case RS_EVENT_QR_CHALLENGE:
            w.write_u64(ev.data.qr_challenge.request_id);
            w.write_cstr(ev.data.qr_challenge.url);
            break;
        case RS_EVENT_GUARD_CHALLENGE:
            w.write_u64(ev.data.guard_challenge.request_id);
            w.write_u32(ev.data.guard_challenge.method);
            w.write_bool(ev.data.guard_challenge.previous_incorrect);
            w.write_cstr(ev.data.guard_challenge.challenge_id);
            w.write_cstr(ev.data.guard_challenge.instructions);
            w.write_u8(ev.data.guard_challenge.reserved[0]);
            w.write_u8(ev.data.guard_challenge.reserved[1]);
            break;
        case RS_EVENT_CREDENTIALS:
            w.write_u64(ev.data.credentials.request_id);
            w.write_cstr(ev.data.credentials.username);
            // Section 8: never leak permanent refresh tokens across IPC boundaries.
            w.write_str(allow_credentials && ev.data.credentials.refresh_token
                ? std::string_view(ev.data.credentials.refresh_token)
                : std::string_view{});
            break;
        case RS_EVENT_PERSONA:
            write_account(w, ev.data.persona.account);
            break;
        case RS_EVENT_FRIENDS: {
            w.write_bool(ev.data.friends.changed);
            w.write_bool(ev.data.friends.incremental);
            const uint32_t c = ev.data.friends.friends
                ? std::min<uint32_t>(ev.data.friends.count, kMaxIpcItems)
                : 0u;
            w.write_u32(c);
            for (uint32_t i = 0; i < c; ++i) {
                write_friend(w, ev.data.friends.friends[i]);
            }
            break;
        }
        case RS_EVENT_PLAYING_SESSION:
            w.write_bool(ev.data.playing_session.playing_session.playing_blocked);
            w.write_u32(ev.data.playing_session.playing_session.playing_app_id);
            break;
        case RS_EVENT_CHAT_MESSAGE:
            w.write_u64(ev.data.chat_message.message.friend_steam_id);
            w.write_u64(ev.data.chat_message.message.sender_steam_id);
            w.write_u32(ev.data.chat_message.message.timestamp_unix);
            w.write_u32(ev.data.chat_message.message.ordinal);
            w.write_u32(ev.data.chat_message.message.state);
            w.write_bool(ev.data.chat_message.message.outgoing);
            w.write_cstr(ev.data.chat_message.message.message_id);
            w.write_cstr(ev.data.chat_message.message.text);
            break;
        case RS_EVENT_CHAT_TYPING:
            w.write_u64(ev.data.chat_typing.friend_steam_id);
            break;
        case RS_EVENT_GAME_INVITE:
            write_invite(w, ev.data.game_invite.invite);
            break;
        case RS_EVENT_RICH_PRESENCE: {
            w.write_u64(ev.data.rich_presence.entry.friend_steam_id);
            w.write_u32(ev.data.rich_presence.entry.app_id);
            const uint32_t kc = ev.data.rich_presence.entry.kvs
                ? std::min<uint32_t>(ev.data.rich_presence.entry.kv_count, 512u)
                : 0u;
            w.write_u32(kc);
            for (uint32_t i = 0; i < kc; ++i) {
                w.write_cstr(ev.data.rich_presence.entry.kvs[i].key);
                w.write_cstr(ev.data.rich_presence.entry.kvs[i].value);
            }
            break;
        }
        case RS_EVENT_HEARTBEAT:
            w.write_u32(ev.data.heartbeat.state);
            w.write_u64(ev.data.heartbeat.sequence);
            w.write_u64(ev.data.heartbeat.session_epoch);
            break;
        default:
            break;
    }
    return w.take();
}

} // namespace

// ============================================================================
// IpcSessionDispatcher
// ============================================================================

std::shared_ptr<IpcSessionDispatcher> IpcSessionDispatcher::create(
    std::shared_ptr<session::SessionManager> manager,
    session::ProfileSessionConfig config,
    IpcServer* server,
    rs_error_t* out_error) {
    if (out_error) *out_error = RS_OK;
    if (!manager || !server) {
        if (out_error) *out_error = RS_ERR_INVALID_ARG;
        return nullptr;
    }

    auto dispatcher = std::shared_ptr<IpcSessionDispatcher>(
        new IpcSessionDispatcher(server, std::move(manager)));
    std::shared_ptr<session::ProfileSession> created;
    const rs_error_t err = dispatcher->manager_->create_session(
        std::move(config),
        &IpcSessionDispatcher::on_session_event,
        dispatcher.get(),
        created);
    if (err != RS_OK || !created) {
        if (out_error) *out_error = (err != RS_OK) ? err : RS_ERR_INTERNAL;
        return nullptr;
    }

    dispatcher->session_ = std::move(created);
    std::weak_ptr<IpcSessionDispatcher> weak = dispatcher;
    server->set_request_handler([weak](const std::shared_ptr<IpcRequestContext>& req) {
        if (auto self = weak.lock()) {
            self->handle_ipc_request(req);
        } else if (req) {
            req->reply_error(RS_ERR_NOT_INITIALIZED, 0, RS_FAIL_REASON_NONE, 0, "dispatcher_stopped");
        }
    });
    return dispatcher;
}

IpcSessionDispatcher::IpcSessionDispatcher(
    IpcServer* server,
    std::shared_ptr<session::SessionManager> manager)
    : server_(server),
      manager_(std::move(manager)) {}

IpcSessionDispatcher::~IpcSessionDispatcher() {
    stop();
}

void IpcSessionDispatcher::stop() {
    if (stopping_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (server_) {
        server_->set_request_handler({});
    }
    if (session_) {
        if (manager_) {
            manager_->destroy_session(session_);
        } else {
            session_->destroy();
        }
    }
}

void IpcSessionDispatcher::on_session_event(const rs_event_t* event, void* user_data) {
    auto* self = static_cast<IpcSessionDispatcher*>(user_data);
    if (self && event) {
        self->handle_session_event(event);
    }
}

void IpcSessionDispatcher::handle_session_event(const rs_event_t* event) {
    if (!event || !server_ || stopping_.load(std::memory_order_acquire)) {
        return;
    }
    if (event->kind == RS_EVENT_STATE && event->session_epoch > 0) {
        server_->update_session_epoch(event->session_epoch);
    }
    const auto wire = encode_event(*event, false);
    server_->send_event(static_cast<uint32_t>(IpcMsgType::Event), wire, event->session_epoch);
}

void IpcSessionDispatcher::handle_ipc_request(const std::shared_ptr<IpcRequestContext>& req) {
    if (!req) return;
    if (stopping_.load(std::memory_order_acquire) || !session_ || session_->is_destroyed()) {
        req->reply_error(RS_ERR_NOT_INITIALIZED, 0, RS_FAIL_REASON_NONE, 0, "not_initialized");
        return;
    }
    if (req->is_cancelled()) {
        req->reply_error(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_UM_JOB_CANCELLED, 0, "cancelled");
        return;
    }

    auto reply_result_error = [&](const rs_result_info_t* res) {
        if (!res) {
            req->reply_error(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "internal");
            return;
        }
        req->reply_error(
            res->error,
            res->steam_eresult,
            res->reason_enum,
            res->retry_after_sec,
            res->detail_code);
    };

    const auto type = static_cast<IpcMsgType>(req->msg_type());
    const std::span<const uint8_t> body(req->payload().data(), req->payload().size());

    switch (type) {
        case IpcMsgType::Handshake: {
            BinaryReader reader(body);
            uint32_t abi = 0, tag = 0, features = 0;
            if (!reader.read_u32(abi) || RS_ABI_VERSION_MAJOR_OF(abi) != RS_ABI_VERSION_MAJOR) {
                req->reply_error(RS_ERR_ABI_MISMATCH, 0, RS_FAIL_REASON_NONE, 0, "abi_mismatch");
                return;
            }
            const bool extended = !reader.at_end();
            if (extended && (!reader.read_u32(tag) || tag != kIpcFeatureEnvelope ||
                             !reader.read_u32(features) || !reader.at_end())) {
                req->reply_error(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "invalid_handshake");
                return;
            }
            BinaryWriter w;
            w.write_u32(kIpcWireCodecVersion);
            w.write_u32(RS_ABI_VERSION);
            w.write_u64(session_->current_epoch());
            w.write_u64(current_process_id());
            if (extended) {
                w.write_u32(kIpcFeatureEnvelope);
                w.write_u32(features & kIpcFeatures);
            }
            req->reply(w.data(), static_cast<uint32_t>(IpcMsgType::Handshake));
            return;
        }
        case IpcMsgType::Ping: {
            req->reply({}, static_cast<uint32_t>(IpcMsgType::Pong));
            return;
        }
        case IpcMsgType::SessionGetSnapshot: {
            rs_session_snapshot_t* snap = nullptr;
            const rs_error_t err = session_->get_snapshot(&snap);
            if (err != RS_OK || !snap) {
                req->reply_error(err != RS_OK ? err : RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "snapshot_failed");
                return;
            }
            const auto wire = encode_session_snapshot(*snap);
            session::ProfileSession::free_session_snapshot(snap);
            req->reply(wire);
            return;
        }
        case IpcMsgType::AuthBeginQr: {
            BinaryReader r(body);
            std::string friendly;
            bool persistent = true;
            if (!r.read_str(friendly) || !r.read_bool(persistent) || !r.at_end()) {
                req->reply_error(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_arg");
                return;
            }
            struct AuthCtx { std::shared_ptr<IpcRequestContext> req; };
            auto* actx = new AuthCtx{req};
            rs_request_id_t inner_id = RS_REQUEST_ID_INVALID;
            const rs_error_t err = session_->begin_qr_auth(
                friendly, persistent, &inner_id,
                [](rs_request_id_t, const rs_result_info_t* res, const rs_account_info_t* acct, void* raw) {
                    auto* c = static_cast<AuthCtx*>(raw);
                    if (res && res->error == RS_OK) {
                        const auto wire = encode_auth_outcome(acct, nullptr);
                        c->req->reply(wire);
                    } else {
                        c->req->reply_error(
                            res ? res->error : RS_ERR_INTERNAL,
                            res ? res->steam_eresult : 0,
                            res ? res->reason_enum : RS_FAIL_REASON_NONE,
                            res ? res->retry_after_sec : 0,
                            res ? res->detail_code : "error");
                    }
                    delete c;
                },
                actx);
            if (err != RS_OK) {
                delete actx;
                req->reply_error(err, 0, RS_FAIL_REASON_NONE, 0, "begin_qr_failed");
                return;
            }
            std::weak_ptr<session::ProfileSession> weak_sess = session_;
            req->set_cancel_handler([weak_sess, inner_id]() {
                if (auto s = weak_sess.lock()) (void)s->cancel_request(inner_id);
            });
            return;
        }
        case IpcMsgType::AuthBeginCredentials: {
            BinaryReader r(body);
            std::string user, pass, friendly;
            bool persistent = true;
            const bool parsed = r.read_str(user) && r.read_str(pass) && r.read_str(friendly) &&
                                r.read_bool(persistent) && r.at_end();
            req->clear_payload();
            if (!parsed || user.empty() || pass.empty()) {
                if (!pass.empty()) OPENSSL_cleanse(pass.data(), pass.size());
                req->reply_error(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_arg");
                return;
            }
            core::SecretBuffer pw_buf(pass);
            OPENSSL_cleanse(pass.data(), pass.size());
            struct AuthCtx { std::shared_ptr<IpcRequestContext> req; };
            auto* actx = new AuthCtx{req};
            rs_request_id_t inner_id = RS_REQUEST_ID_INVALID;
            const rs_error_t err = session_->begin_credentials_auth(
                user, std::move(pw_buf), friendly, persistent, &inner_id,
                [](rs_request_id_t, const rs_result_info_t* res, const rs_account_info_t* acct, void* raw) {
                    auto* c = static_cast<AuthCtx*>(raw);
                    if (res && res->error == RS_OK) {
                        const auto wire = encode_auth_outcome(acct, nullptr);
                        c->req->reply(wire);
                    } else {
                        c->req->reply_error(
                            res ? res->error : RS_ERR_INTERNAL,
                            res ? res->steam_eresult : 0,
                            res ? res->reason_enum : RS_FAIL_REASON_NONE,
                            res ? res->retry_after_sec : 0,
                            res ? res->detail_code : "error");
                    }
                    delete c;
                },
                actx);
            if (err != RS_OK) {
                delete actx;
                req->reply_error(err, 0, RS_FAIL_REASON_NONE, 0, "begin_credentials_failed");
                return;
            }
            std::weak_ptr<session::ProfileSession> weak_sess = session_;
            req->set_cancel_handler([weak_sess, inner_id]() {
                if (auto s = weak_sess.lock()) (void)s->cancel_request(inner_id);
            });
            return;
        }
        case IpcMsgType::AuthSelectGuard: {
            BinaryReader r(body);
            std::string challenge_id;
            uint32_t method = 0;
            if (!r.read_str(challenge_id) || !r.read_u32(method) || !r.at_end()) {
                req->reply_error(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_arg");
                return;
            }
            const auto err = session_->select_guard_method(challenge_id, method);
            if (err == RS_OK) req->reply({});
            else req->reply_error(err, 0, RS_FAIL_REASON_NONE, 0, "select_guard_failed");
            return;
        }
        case IpcMsgType::AuthSubmitGuard: {
            BinaryReader r(body);
            std::string challenge_id, code;
            const bool parsed = r.read_str(challenge_id) && r.read_str(code) && r.at_end();
            req->clear_payload();
            if (!parsed) {
                if (!code.empty()) OPENSSL_cleanse(code.data(), code.size());
                req->reply_error(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_arg");
                return;
            }
            struct StatusCtx { std::shared_ptr<IpcRequestContext> req; };
            auto* sctx = new StatusCtx{req};
            rs_request_id_t inner_id = RS_REQUEST_ID_INVALID;
            const rs_error_t err = session_->submit_guard_code(
                challenge_id, code, &inner_id,
                [](rs_request_id_t, const rs_result_info_t* res, void* raw) {
                    auto* c = static_cast<StatusCtx*>(raw);
                    if (res && res->error == RS_OK) {
                        c->req->reply({});
                    } else {
                        c->req->reply_error(
                            res ? res->error : RS_ERR_INTERNAL,
                            res ? res->steam_eresult : 0,
                            res ? res->reason_enum : RS_FAIL_REASON_NONE,
                            res ? res->retry_after_sec : 0,
                            res ? res->detail_code : "error");
                    }
                    delete c;
                },
                sctx);
            if (!code.empty()) OPENSSL_cleanse(code.data(), code.size());
            if (err != RS_OK) {
                delete sctx;
                req->reply_error(err, 0, RS_FAIL_REASON_NONE, 0, "submit_guard_failed");
            }
            return;
        }
        case IpcMsgType::SessionConnect: {
            BinaryReader r(body);
            std::string user, token;
            uint32_t login_id = 0, flags = 0;
            const bool parsed = r.read_str(user) && r.read_str(token) &&
                                r.read_u32(login_id) && r.read_u32(flags) && r.at_end();
            req->clear_payload();
            if (!parsed || user.empty() || token.empty()) {
                if (!token.empty()) OPENSSL_cleanse(token.data(), token.size());
                req->reply_error(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_arg");
                return;
            }
            core::SecretBuffer tok_buf(token);
            OPENSSL_cleanse(token.data(), token.size());
            struct ConnCtx { std::shared_ptr<IpcRequestContext> req; };
            auto* cctx = new ConnCtx{req};
            rs_request_id_t inner_id = RS_REQUEST_ID_INVALID;
            const rs_error_t err = session_->connect_with_token(
                user, std::move(tok_buf), login_id, flags, &inner_id,
                [](rs_request_id_t, const rs_result_info_t* res, const rs_account_info_t* acct, bool already, void* raw) {
                    auto* c = static_cast<ConnCtx*>(raw);
                    if (res && res->error == RS_OK) {
                        const auto wire = encode_auth_outcome(acct, &already);
                        c->req->reply(wire);
                    } else {
                        c->req->reply_error(
                            res ? res->error : RS_ERR_INTERNAL,
                            res ? res->steam_eresult : 0,
                            res ? res->reason_enum : RS_FAIL_REASON_NONE,
                            res ? res->retry_after_sec : 0,
                            res ? res->detail_code : "error");
                    }
                    delete c;
                },
                cctx);
            if (err != RS_OK) {
                delete cctx;
                req->reply_error(err, 0, RS_FAIL_REASON_NONE, 0, "connect_failed");
                return;
            }
            std::weak_ptr<session::ProfileSession> weak_sess = session_;
            req->set_cancel_handler([weak_sess, inner_id]() {
                if (auto s = weak_sess.lock()) (void)s->cancel_request(inner_id);
            });
            return;
        }
        case IpcMsgType::SessionReconnect: {
            struct ConnCtx { std::shared_ptr<IpcRequestContext> req; };
            auto* cctx = new ConnCtx{req};
            rs_request_id_t inner_id = RS_REQUEST_ID_INVALID;
            const rs_error_t err = session_->reconnect(
                &inner_id,
                [](rs_request_id_t, const rs_result_info_t* res, const rs_account_info_t* acct, bool already, void* raw) {
                    auto* c = static_cast<ConnCtx*>(raw);
                    if (res && res->error == RS_OK) {
                        const auto wire = encode_auth_outcome(acct, &already);
                        c->req->reply(wire);
                    } else {
                        c->req->reply_error(
                            res ? res->error : RS_ERR_INTERNAL,
                            res ? res->steam_eresult : 0,
                            res ? res->reason_enum : RS_FAIL_REASON_NONE,
                            res ? res->retry_after_sec : 0,
                            res ? res->detail_code : "error");
                    }
                    delete c;
                },
                cctx);
            if (err != RS_OK) {
                delete cctx;
                req->reply_error(err, 0, RS_FAIL_REASON_NONE, 0, "reconnect_failed");
                return;
            }
            std::weak_ptr<session::ProfileSession> weak_sess = session_;
            req->set_cancel_handler([weak_sess, inner_id]() {
                if (auto s = weak_sess.lock()) (void)s->cancel_request(inner_id);
            });
            return;
        }
        case IpcMsgType::SessionGoOffline: {
            struct StatusCtx { std::shared_ptr<IpcRequestContext> req; };
            auto* sctx = new StatusCtx{req};
            rs_request_id_t inner_id = RS_REQUEST_ID_INVALID;
            const rs_error_t err = session_->go_offline(
                &inner_id,
                [](rs_request_id_t, const rs_result_info_t* res, void* raw) {
                    auto* c = static_cast<StatusCtx*>(raw);
                    if (res && res->error == RS_OK) c->req->reply({});
                    else c->req->reply_error(
                        res ? res->error : RS_ERR_INTERNAL,
                        res ? res->steam_eresult : 0,
                        res ? res->reason_enum : RS_FAIL_REASON_NONE,
                        res ? res->retry_after_sec : 0,
                        res ? res->detail_code : "error");
                    delete c;
                },
                sctx);
            if (err != RS_OK) {
                delete sctx;
                req->reply_error(err, 0, RS_FAIL_REASON_NONE, 0, "go_offline_failed");
            }
            return;
        }
        case IpcMsgType::SessionLogout: {
            BinaryReader r(body);
            bool forget = false;
            if (!r.read_bool(forget) || !r.at_end()) {
                req->reply_error(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_arg");
                return;
            }
            struct StatusCtx { std::shared_ptr<IpcRequestContext> req; };
            auto* sctx = new StatusCtx{req};
            rs_request_id_t inner_id = RS_REQUEST_ID_INVALID;
            const rs_error_t err = session_->logout(
                forget, &inner_id,
                [](rs_request_id_t, const rs_result_info_t* res, void* raw) {
                    auto* c = static_cast<StatusCtx*>(raw);
                    if (res && res->error == RS_OK) c->req->reply({});
                    else c->req->reply_error(
                        res ? res->error : RS_ERR_INTERNAL,
                        res ? res->steam_eresult : 0,
                        res ? res->reason_enum : RS_FAIL_REASON_NONE,
                        res ? res->retry_after_sec : 0,
                        res ? res->detail_code : "error");
                    delete c;
                },
                sctx);
            if (err != RS_OK) {
                delete sctx;
                req->reply_error(err, 0, RS_FAIL_REASON_NONE, 0, "logout_failed");
            }
            return;
        }
        case IpcMsgType::LibraryFetch:
        case IpcMsgType::LibraryFetchStream: {
            BinaryReader r(body);
            const bool extended = type == IpcMsgType::LibraryFetchStream;
            bool paged = false, include_free = true, include_played = true;
            uint32_t page_size = 250;
            std::string lang;
            if ((extended && !r.read_bool(paged)) || !r.read_bool(include_free) ||
                !r.read_bool(include_played) || !r.read_u32(page_size) ||
                !r.read_str(lang) || lang.size() > 32 || lang.find('\0') != lang.npos || !r.at_end()) {
                req->reply_error(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_arg");
                return;
            }
            struct Context {
                std::shared_ptr<IpcRequestContext> request;
                std::weak_ptr<session::ProfileSession> session;
                bool extended, paged;
                uint32_t page_size;
                uint32_t sent_pages{0};
            };
            auto* context = new Context{req, session_, extended, paged,
                page_size == 0 ? 50u : std::min(page_size, 50u)};
            rs_request_id_t inner_id = RS_REQUEST_ID_INVALID;
            const rs_error_t err = session_->fetch_library(
                paged, include_free, include_played, context->page_size, std::move(lang), &inner_id,
                [](rs_request_id_t, const rs_result_info_t* res, const rs_library_snapshot_t* snap, void* raw) {
                    auto* c = static_cast<Context*>(raw);
                    std::unique_ptr<Context> completed;
                    if (!res || res->error != RS_OK || !snap || snap->is_final_page) completed.reset(c);
                    const auto& request = c->request;
                    if (request->is_replied()) return;
                    const auto session = c->session.lock();
                    if (request->is_cancelled() || !session || session->current_epoch() != request->session_epoch()) {
                        request->reply_error(RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "stale_session_epoch");
                    } else if (!res || res->error != RS_OK || !snap) {
                        request->reply_error(
                            res && res->error != RS_OK ? res->error : RS_ERR_INTERNAL,
                            res ? res->steam_eresult : 0, res ? res->reason_enum : RS_FAIL_REASON_NONE,
                            res ? res->retry_after_sec : 0, res ? res->detail_code : "library_failed");
                    } else {
                        try {
                            uint32_t offset = 0;
                            auto page = *snap;
                            do {
                                page.page_index = c->sent_pages++;
                                page.games = snap->games ? snap->games + offset : nullptr;
                                const auto remaining = snap->game_count - offset;
                                page.game_count = c->paged ? std::min(c->page_size, remaining) : remaining;
                                std::vector<uint8_t> encoded;
                                do {
                                    page.is_final_page = snap->is_final_page && page.game_count == remaining;
                                    encoded = encode_library_snapshot(page, c->extended);
                                    if (!encoded.empty() || !c->paged || page.game_count <= 1) break;
                                    page.game_count /= 2;
                                } while (true);
                                if (encoded.empty()) {
                                    request->reply_error(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "ipc_payload_too_large");
                                    return;
                                }
                                if (request->is_cancelled() || session->current_epoch() != request->session_epoch()) {
                                    request->reply_error(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled");
                                    return;
                                }
                                if (page.is_final_page) {
                                    request->reply(encoded);
                                    return;
                                }
                                if (!request->reply_part(encoded)) return;
                                offset += page.game_count;
                            } while (offset < snap->game_count);
                        } catch (...) {
                            request->reply_error(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "ipc_encode_failed");
                        }
                    }
                }, context);
            if (err != RS_OK) {
                delete context;
                req->reply_error(err, 0, RS_FAIL_REASON_NONE, 0, "library_failed");
                return;
            }
            req->set_cancel_handler([session = std::weak_ptr(session_), inner_id]() {
                if (auto active = session.lock()) (void)active->cancel_request(inner_id);
            });
            return;
        }
        case IpcMsgType::FriendsFetch: {
            BinaryReader r(body);
            uint32_t offset = 0, limit = 0;
            if (!r.read_u32(offset) || !r.read_u32(limit) || !r.at_end()) {
                req->reply_error(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_arg");
                return;
            }
            struct FrCtx { std::shared_ptr<IpcRequestContext> req; };
            auto* fctx = new FrCtx{req};
            rs_request_id_t inner_id = RS_REQUEST_ID_INVALID;
            const rs_error_t err = session_->fetch_friends(
                offset, limit, &inner_id,
                [](rs_request_id_t, const rs_result_info_t* res, const rs_friends_snapshot_t* snap, void* raw) {
                    auto* c = static_cast<FrCtx*>(raw);
                    if (res && res->error == RS_OK && snap) {
                        const auto wire = encode_friends_snapshot(*snap);
                        c->req->reply(wire);
                    } else {
                        c->req->reply_error(
                            res ? res->error : RS_ERR_INTERNAL,
                            res ? res->steam_eresult : 0,
                            res ? res->reason_enum : RS_FAIL_REASON_NONE,
                            res ? res->retry_after_sec : 0,
                            res ? res->detail_code : "friends_failed");
                    }
                    delete c;
                },
                fctx);
            if (err != RS_OK) {
                delete fctx;
                req->reply_error(err, 0, RS_FAIL_REASON_NONE, 0, "friends_failed");
            }
            return;
        }
        case IpcMsgType::SocialSetPresence: {
            BinaryReader r(body);
            uint32_t ps = 0;
            if (!r.read_u32(ps) || !r.at_end()) {
                req->reply_error(RS_ERR_INVALID_ARG, 0, RS_FAIL_REASON_NONE, 0, "invalid_arg");
                return;
            }
            struct StatusCtx { std::shared_ptr<IpcRequestContext> req; };
            auto* sctx = new StatusCtx{req};
            rs_request_id_t inner_id = RS_REQUEST_ID_INVALID;
            const rs_error_t err = session_->set_presence(
                ps, &inner_id,
                [](rs_request_id_t, const rs_result_info_t* res, void* raw) {
                    auto* c = static_cast<StatusCtx*>(raw);
                    if (res && res->error == RS_OK) c->req->reply({});
                    else c->req->reply_error(
                        res ? res->error : RS_ERR_INTERNAL,
                        res ? res->steam_eresult : 0,
                        res ? res->reason_enum : RS_FAIL_REASON_NONE,
                        res ? res->retry_after_sec : 0,
                        res ? res->detail_code : "presence_failed");
                    delete c;
                },
                sctx);
            if (err != RS_OK) {
                delete sctx;
                req->reply_error(err, 0, RS_FAIL_REASON_NONE, 0, "presence_failed");
            }
            return;
        }
        default:
            (void)reply_result_error;
            if (dispatch_core_operation(session_, req, body) ||
                dispatch_store_operation(session_, req, body)) return;
            req->reply_error(RS_ERR_NOT_IMPLEMENTED, 0, RS_FAIL_REASON_NONE, 0, "unsupported_ipc_message");
            return;
    }
}

// ============================================================================
// IpcSessionClient
// ============================================================================

IpcSessionClient::IpcSessionClient(
    session::ProfileSessionConfig config,
    std::array<uint8_t, kIpcSecretBytes> session_secret,
    const core::Logger* logger,
    rs_event_callback_t on_event,
    void* event_user_data)
    : config_(std::move(config)),
      secret_(session_secret),
      logger_(logger),
      on_event_(on_event),
      event_user_data_(event_user_data) {
    OPENSSL_cleanse(session_secret.data(), session_secret.size());
}

IpcSessionClient::~IpcSessionClient() {
    OPENSSL_cleanse(secret_.data(), secret_.size());
    destroy();
}

rs_error_t IpcSessionClient::connect_and_handshake() {
    if (destroying_.load(std::memory_order_acquire)) {
        return RS_ERR_NOT_INITIALIZED;
    }
    if (config_.ipc_socket_path.empty()) {
        OPENSSL_cleanse(secret_.data(), secret_.size());
        return RS_ERR_INVALID_ARG;
    }

    IpcClientConfig cfg;
    cfg.session_secret = secret_;
    cfg.profile_uuid = config_.profile_uuid;
    cfg.session_epoch = 1;
    cfg.default_timeout = std::chrono::seconds(
        config_.request_timeout_sec > 0 ? config_.request_timeout_sec : 30u);
    cfg.enforce_profile_uuid = (config_.profile_uuid != std::array<uint8_t, 16>{});
    cfg.require_same_uid = true;
    OPENSSL_cleanse(secret_.data(), secret_.size());

    auto client = std::make_unique<IpcClient>(cfg);
    OPENSSL_cleanse(cfg.session_secret.data(), cfg.session_secret.size());

    std::weak_ptr<IpcSessionClient> weak = weak_from_this();
    client->set_event_callback([weak](uint32_t msg_type, uint64_t epoch, std::span<const uint8_t> payload) {
        if (auto self = weak.lock()) {
            self->handle_remote_event(msg_type, epoch, payload);
        }
    });
    client->set_disconnect_callback([weak](rs_error_t reason) {
        if (auto self = weak.lock()) {
            self->handle_remote_disconnect(reason);
        }
    });

    if (!client->connect_endpoint(config_.ipc_socket_path)) {
        if (logger_) {
            logger_->warn("IpcSessionClient", "Failed to connect to IPC endpoint");
        }
        return RS_ERR_NETWORK;
    }

    auto done = std::make_shared<std::promise<std::pair<rs_result_info_t, std::vector<uint8_t>>>>();
    auto fut = done->get_future();
    BinaryWriter hw;
    hw.write_u32(RS_ABI_VERSION);
    hw.write_u32(kIpcFeatureEnvelope);
    hw.write_u32(kIpcFeatures);
    const uint64_t hs_id = client->send_request(
        static_cast<uint32_t>(IpcMsgType::Handshake),
        hw.data(),
        [done](const rs_result_info_t& st, std::vector<uint8_t>&& payload) {
            done->set_value({st, std::move(payload)});
        },
        std::chrono::seconds(5));
    if (hs_id == 0) {
        client->close();
        return RS_ERR_DISCONNECTED;
    }

    if (fut.wait_for(std::chrono::seconds(6)) != std::future_status::ready) {
        client->close();
        return RS_ERR_TIMEOUT;
    }

    const auto [st, reply] = fut.get();
    if (st.error != RS_OK) {
        client->close();
        return (st.error == RS_ERR_DISCONNECTED) ? RS_ERR_AUTH_REQUIRED : st.error;
    }

    BinaryReader hr(reply);
    uint32_t wire_ver = 0, server_abi = 0;
    uint64_t server_epoch = 1, server_pid = 0;
    if (!hr.read_u32(wire_ver) || !hr.read_u32(server_abi) ||
        !hr.read_u64(server_epoch) || !hr.read_u64(server_pid)) {
        client->close();
        return RS_ERR_PROTOCOL;
    }
    if (!hr.at_end()) {
        uint32_t tag = 0, features = 0;
        if (!hr.read_u32(tag) || tag != kIpcFeatureEnvelope || !hr.read_u32(features) || !hr.at_end()) {
            client->close();
            return RS_ERR_PROTOCOL;
        }
        features_ = features & kIpcFeatures;
    }
    (void)server_pid;
    if (wire_ver != kIpcWireCodecVersion ||
        RS_ABI_VERSION_MAJOR_OF(server_abi) != RS_ABI_VERSION_MAJOR) {
        client->close();
        return RS_ERR_ABI_MISMATCH;
    }

    auto observed = session_epoch_.load(std::memory_order_acquire);
    while (observed < server_epoch && !session_epoch_.compare_exchange_weak(observed, server_epoch)) {}
    client->update_session_epoch(current_epoch());

    client_ = std::move(client);
    return RS_OK;
}

void IpcSessionClient::destroy() {
    if (destroying_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (client_) {
        client_->set_event_callback({});
        client_->set_disconnect_callback({});
        client_->close();
    }
    {
        std::lock_guard<std::mutex> lock(req_mutex_);
        active_ipc_ids_.clear();
    }

    std::unique_lock<std::mutex> lock(cb_mutex_);
    const auto tid = std::this_thread::get_id();
    const auto callback = active_callback_threads_.find(tid);
    const size_t target = callback == active_callback_threads_.end() ? 0u : callback->second;
    cb_cv_.wait(lock, [&]() { return active_callbacks_ <= target; });
    on_event_ = nullptr;
    event_user_data_ = nullptr;
}

rs_request_id_t IpcSessionClient::allocate_req_id() noexcept {
    return next_request_id_.fetch_add(1, std::memory_order_relaxed);
}

rs_error_t IpcSessionClient::submit_extension(
    IpcMsgType type,
    std::span<const uint8_t> payload,
    rs_request_id_t* out_req_id,
    ExtensionCompletion completion) {
    if (!out_req_id) return RS_ERR_INVALID_ARG;
    *out_req_id = RS_REQUEST_ID_INVALID;
    if (!completion) return RS_ERR_INVALID_ARG;
    const auto feature = static_cast<uint32_t>(type) >= 120u ? kIpcFeatureStore : kIpcFeatureCore;
    if ((features_ & feature) == 0) return RS_ERR_NOT_IMPLEMENTED;
    return submit_request(type, payload, out_req_id,
        [completion = std::move(completion)](auto id, const auto& status, auto bytes, bool) {
            completion(id, status, bytes);
        }, false, true);
}

rs_error_t IpcSessionClient::submit_request(IpcMsgType type, std::span<const uint8_t> payload,
    rs_request_id_t* out, RequestCompletion completion, bool streamed, bool epoch_bound) {
    if (!out) return RS_ERR_INVALID_ARG;
    *out = RS_REQUEST_ID_INVALID;
    if (!completion || payload.size() > kIpcMaxPayloadBytes) return RS_ERR_INVALID_ARG;
    if (destroying_.load(std::memory_order_acquire) || !client_) return RS_ERR_NOT_INITIALIZED;

    const auto public_id = allocate_req_id();
    const auto request_epoch = current_epoch();
    const bool auth = type == IpcMsgType::AuthBeginQr || type == IpcMsgType::AuthBeginCredentials;
    if (auth) {
        rs_request_id_t idle = RS_REQUEST_ID_INVALID;
        if (!auth_request_id_.compare_exchange_strong(idle, public_id, std::memory_order_acq_rel)) return RS_ERR_BUSY;
    }
    {
        std::lock_guard lock(req_mutex_);
        active_ipc_ids_.emplace(public_id, 0);
    }
    auto receive = [self = shared_from_this(), public_id, request_epoch, epoch_bound, auth,
                    completion = std::move(completion)]
        (const rs_result_info_t& status, std::vector<uint8_t>&& response, bool final) {
            if (final) {
                if (auth) {
                    auto current = public_id;
                    (void)self->auth_request_id_.compare_exchange_strong(current, RS_REQUEST_ID_INVALID);
                }
                self->untrack_request(public_id);
            }
            self->invoke_callback_guarded([&]() {
                if (epoch_bound && status.error == RS_OK && self->current_epoch() != request_epoch) {
                    if (final) {
                        const auto stale = core::make_result_info(
                            RS_ERR_DISCONNECTED, 0, RS_FAIL_REASON_NONE, 0, "stale_session_epoch");
                        completion(public_id, stale, {}, true);
                    }
                    return;
                }
                completion(public_id, status, response, final);
            });
        };
    const auto ipc_id = streamed
        ? client_->send_streaming_request(static_cast<uint32_t>(type), payload, std::move(receive))
        : client_->send_request(static_cast<uint32_t>(type), payload,
            [receive = std::move(receive)](const auto& status, auto&& response) {
                receive(status, std::move(response), true);
            });

    // A reply may arrive before send_request returns.
    bool cancel_after_send = false;
    {
        std::lock_guard lock(req_mutex_);
        const auto pending = active_ipc_ids_.find(public_id);
        if (pending != active_ipc_ids_.end()) {
            if (ipc_id == 0) {
                active_ipc_ids_.erase(pending);
                if (auth) {
                    auto current = public_id;
                    (void)auth_request_id_.compare_exchange_strong(current, RS_REQUEST_ID_INVALID);
                }
                return RS_ERR_DISCONNECTED;
            }
            cancel_after_send = pending->second == std::numeric_limits<uint64_t>::max();
            pending->second = ipc_id;
        }
    }
    *out = public_id;
    if (cancel_after_send) (void)client_->cancel_request(ipc_id);
    return RS_OK;
}

void IpcSessionClient::untrack_request(rs_request_id_t public_id) {
    std::lock_guard<std::mutex> lock(req_mutex_);
    active_ipc_ids_.erase(public_id);
}

void IpcSessionClient::invoke_callback_guarded(const std::function<void()>& fn) {
    if (!fn) return;
    const auto tid = std::this_thread::get_id();
    {
        std::lock_guard<std::mutex> lock(cb_mutex_);
        if (destroying_.load(std::memory_order_acquire)) {
            return;
        }
        ++active_callbacks_;
        ++active_callback_threads_[tid];
    }
    try {
        fn();
    } catch (...) {
    }
    {
        std::lock_guard<std::mutex> lock(cb_mutex_);
        auto thread = active_callback_threads_.find(tid);
        if (thread != active_callback_threads_.end() && --thread->second == 0) {
            active_callback_threads_.erase(thread);
        }
        if (active_callbacks_ > 0) --active_callbacks_;
    }
    cb_cv_.notify_all();
}

void IpcSessionClient::handle_remote_event(
    uint32_t msg_type,
    uint64_t session_epoch,
    std::span<const uint8_t> payload) {
    if (destroying_.load(std::memory_order_acquire)) return;
    if (msg_type != static_cast<uint32_t>(IpcMsgType::Event)) return;

    BinaryReader r(payload);
    rs_event_t ev{};
    ev.header = RS_STRUCT_HEADER_INIT(rs_event_t);
    if (!r.read_u32(ev.kind) || !r.read_u64(ev.sequence) || !r.read_u64(ev.session_epoch)) {
        return;
    }
    if (ev.session_epoch != session_epoch || session_epoch < current_epoch()) return;

    std::string str1, str2, str3;
    std::vector<rs_friend_info_t> friends_vec;
    std::vector<std::pair<std::string, std::string>> kv_storage;
    std::vector<rs_rich_presence_kv_t> kv_c;

    switch (ev.kind) {
        case RS_EVENT_STATE:
            if (!r.read_u32(ev.data.state.state) ||
                !r.read_u32(ev.data.state.result_context) ||
                !r.read_u32(ev.data.state.steam_eresult) ||
                !r.read_bool(ev.data.state.invalidate_credentials) ||
                !r.read_f64(ev.data.state.retry_after_sec) ||
                !r.read_fixed_cstr(ev.data.state.reason) || !r.at_end()) {
                return;
            }
            break;
        case RS_EVENT_QR_CHALLENGE:
            if (!r.read_u64(ev.data.qr_challenge.request_id) || !r.read_str(str1) || !r.at_end()) return;
            ev.data.qr_challenge.request_id = auth_request_id_.load(std::memory_order_acquire);
            if (ev.data.qr_challenge.request_id == RS_REQUEST_ID_INVALID) return;
            ev.data.qr_challenge.url = str1.c_str();
            break;
        case RS_EVENT_GUARD_CHALLENGE:
            if (!r.read_u64(ev.data.guard_challenge.request_id) ||
                !r.read_u32(ev.data.guard_challenge.method) ||
                !r.read_bool(ev.data.guard_challenge.previous_incorrect) ||
                !r.read_fixed_cstr(ev.data.guard_challenge.challenge_id) ||
                !r.read_fixed_cstr(ev.data.guard_challenge.instructions)) {
                return;
            }
            // Older peers do not send the two optional event flags.
            if (!r.at_end() && (!r.read_u8(ev.data.guard_challenge.reserved[0]) ||
                                !r.read_u8(ev.data.guard_challenge.reserved[1]) || !r.at_end())) return;
            ev.data.guard_challenge.request_id = auth_request_id_.load(std::memory_order_acquire);
            if (ev.data.guard_challenge.request_id == RS_REQUEST_ID_INVALID) return;
            break;
        case RS_EVENT_CREDENTIALS:
            if (!r.read_u64(ev.data.credentials.request_id) ||
                !r.read_str(str1) || !r.read_str(str2) || !r.at_end()) {
                return;
            }
            ev.data.credentials.username = str1.c_str();
            ev.data.credentials.refresh_token = str2.c_str();
            break;
        case RS_EVENT_PERSONA:
            if (!read_account(r, ev.data.persona.account) || !r.at_end()) return;
            break;
        case RS_EVENT_FRIENDS: {
            uint32_t c = 0;
            if (!r.read_bool(ev.data.friends.changed) ||
                !r.read_bool(ev.data.friends.incremental) ||
                !r.read_u32(c) || c > kMaxIpcItems) {
                return;
            }
            friends_vec.resize(c);
            for (uint32_t i = 0; i < c; ++i) {
                if (!read_friend(r, friends_vec[i])) return;
            }
            if (!r.at_end()) return;
            ev.data.friends.count = c;
            ev.data.friends.friends = friends_vec.empty() ? nullptr : friends_vec.data();
            break;
        }
        case RS_EVENT_PLAYING_SESSION:
            if (!r.read_bool(ev.data.playing_session.playing_session.playing_blocked) ||
                !r.read_u32(ev.data.playing_session.playing_session.playing_app_id) || !r.at_end()) {
                return;
            }
            break;
        case RS_EVENT_CHAT_MESSAGE:
            if (!r.read_u64(ev.data.chat_message.message.friend_steam_id) ||
                !r.read_u64(ev.data.chat_message.message.sender_steam_id) ||
                !r.read_u32(ev.data.chat_message.message.timestamp_unix) ||
                !r.read_u32(ev.data.chat_message.message.ordinal) ||
                !r.read_u32(ev.data.chat_message.message.state) ||
                !r.read_bool(ev.data.chat_message.message.outgoing) ||
                !r.read_fixed_cstr(ev.data.chat_message.message.message_id) ||
                !r.read_str(str1) || !r.at_end()) {
                return;
            }
            ev.data.chat_message.message.text = str1.c_str();
            break;
        case RS_EVENT_CHAT_TYPING:
            if (!r.read_u64(ev.data.chat_typing.friend_steam_id) || !r.at_end()) return;
            break;
        case RS_EVENT_GAME_INVITE:
            if (!read_invite(r, ev.data.game_invite.invite) || !r.at_end()) return;
            break;
        case RS_EVENT_RICH_PRESENCE: {
            uint32_t kc = 0;
            if (!r.read_u64(ev.data.rich_presence.entry.friend_steam_id) ||
                !r.read_u32(ev.data.rich_presence.entry.app_id) ||
                !r.read_u32(kc) || kc > 512u) {
                return;
            }
            kv_storage.resize(kc);
            for (uint32_t i = 0; i < kc; ++i) {
                if (!r.read_str(kv_storage[i].first) || !r.read_str(kv_storage[i].second)) return;
            }
            if (!r.at_end()) return;
            kv_c.reserve(kc);
            for (const auto& [k, v] : kv_storage) {
                kv_c.push_back(rs_rich_presence_kv_t{k.c_str(), v.c_str()});
            }
            ev.data.rich_presence.entry.kv_count = kc;
            ev.data.rich_presence.entry.kvs = kv_c.empty() ? nullptr : kv_c.data();
            break;
        }
        case RS_EVENT_HEARTBEAT:
            if (!r.read_u32(ev.data.heartbeat.state) ||
                !r.read_u64(ev.data.heartbeat.sequence) ||
                !r.read_u64(ev.data.heartbeat.session_epoch) || !r.at_end()) {
                return;
            }
            break;
        default:
            return;
    }

    (void)str3;
    auto sequence = event_sequence_.load(std::memory_order_relaxed);
    do {
        if (ev.sequence <= sequence) return;
    } while (!event_sequence_.compare_exchange_weak(sequence, ev.sequence));
    if (session_epoch > current_epoch()) {
        session_epoch_.store(session_epoch, std::memory_order_release);
        if (client_) client_->update_session_epoch(session_epoch);
    }
    rs_event_callback_t cb = nullptr;
    void* ud = nullptr;
    {
        std::lock_guard<std::mutex> lock(cb_mutex_);
        if (destroying_.load(std::memory_order_acquire) || !on_event_) return;
        cb = on_event_;
        ud = event_user_data_;
    }
    invoke_callback_guarded([&]() { cb(&ev, ud); });
}

void IpcSessionClient::handle_remote_disconnect(rs_error_t) {
    if (destroying_.load(std::memory_order_acquire)) return;
    rs_event_t ev{};
    ev.header = RS_STRUCT_HEADER_INIT(rs_event_t);
    ev.kind = RS_EVENT_STATE;
    ev.sequence = event_sequence_.fetch_add(1, std::memory_order_relaxed) + 1;
    ev.session_epoch = session_epoch_.load(std::memory_order_acquire);
    ev.data.state.state = RS_CONN_OFFLINE;
    ev.data.state.result_context = RS_CONN_CTX_TRANSPORT_CLEANUP;
    core::copy_bounded(ev.data.state.reason, "ipc_disconnected");

    rs_event_callback_t cb = nullptr;
    void* ud = nullptr;
    {
        std::lock_guard<std::mutex> lock(cb_mutex_);
        if (destroying_.load(std::memory_order_acquire) || !on_event_) return;
        cb = on_event_;
        ud = event_user_data_;
    }
    invoke_callback_guarded([&]() { cb(&ev, ud); });
}

rs_error_t IpcSessionClient::cancel_request(rs_request_id_t req_id) {
    if (req_id == RS_REQUEST_ID_INVALID) return RS_ERR_INVALID_ARG;
    if (destroying_.load(std::memory_order_acquire) || !client_) return RS_ERR_NOT_INITIALIZED;
    uint64_t ipc_id = 0;
    {
        std::lock_guard<std::mutex> lock(req_mutex_);
        auto it = active_ipc_ids_.find(req_id);
        if (it == active_ipc_ids_.end()) return RS_OK;
        ipc_id = it->second;
        if (ipc_id == 0) {
            it->second = std::numeric_limits<uint64_t>::max();
            return RS_OK;
        }
    }
    if (ipc_id == std::numeric_limits<uint64_t>::max()) return RS_OK;
    return client_->cancel_request(ipc_id);
}

rs_error_t IpcSessionClient::get_snapshot(rs_session_snapshot_t** out_snapshot) {
    if (!out_snapshot) return RS_ERR_INVALID_ARG;
    *out_snapshot = nullptr;
    if (destroying_.load(std::memory_order_acquire) || !client_) return RS_ERR_NOT_INITIALIZED;

    auto done = std::make_shared<std::promise<std::pair<rs_result_info_t, std::vector<uint8_t>>>>();
    auto fut = done->get_future();
    const uint64_t ipc_id = client_->send_request(
        static_cast<uint32_t>(IpcMsgType::SessionGetSnapshot),
        {},
        [done](const rs_result_info_t& st, std::vector<uint8_t>&& payload) {
            done->set_value({st, std::move(payload)});
        },
        std::chrono::seconds(5));
    if (ipc_id == 0) return RS_ERR_DISCONNECTED;
    if (fut.wait_for(std::chrono::seconds(6)) != std::future_status::ready) return RS_ERR_TIMEOUT;

    const auto [st, payload] = fut.get();
    if (st.error != RS_OK) return st.error;

    rs_session_snapshot_t* snap = decode_session_snapshot(payload);
    if (!snap) return RS_ERR_PROTOCOL;
    *out_snapshot = snap;
    return RS_OK;
}

rs_error_t IpcSessionClient::begin_qr_auth(
    const std::string& friendly, bool persistent, rs_request_id_t* out, rs_auth_callback_t callback, void* context) {
    if (!callback) return RS_ERR_INVALID_ARG;
    BinaryWriter w;
    w.write_str(friendly);
    w.write_bool(persistent);
    return submit_request(IpcMsgType::AuthBeginQr, w.data(), out,
        [callback, context](auto id, const auto& status, auto payload, bool) {
            if (status.error != RS_OK) {
                callback(id, &status, nullptr, context);
                return;
            }
            bool has_account = false;
            rs_account_info_t account{};
            if (decode_auth_outcome(payload, has_account, account, nullptr)) {
                callback(id, &status, has_account ? &account : nullptr, context);
            } else {
                const auto bad = core::make_result_info(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "bad_ipc_payload");
                callback(id, &bad, nullptr, context);
            }
        }, false, false);
}

rs_error_t IpcSessionClient::begin_credentials_auth(
    const std::string& username, core::SecretBuffer password, const std::string& friendly,
    bool persistent, rs_request_id_t* out, rs_auth_callback_t callback, void* context) {
    if (!callback || username.empty() || password.empty()) return RS_ERR_INVALID_ARG;
    BinaryWriter w;
    w.write_str(username);
    w.write_str(password.as_string_view());
    password.clear();
    w.write_str(friendly);
    w.write_bool(persistent);
    auto wire = w.take();
    const auto error = submit_request(IpcMsgType::AuthBeginCredentials, wire, out,
        [callback, context](auto id, const auto& status, auto payload, bool) {
            if (status.error != RS_OK) {
                callback(id, &status, nullptr, context);
                return;
            }
            bool has_account = false;
            rs_account_info_t account{};
            if (decode_auth_outcome(payload, has_account, account, nullptr)) {
                callback(id, &status, has_account ? &account : nullptr, context);
            } else {
                const auto bad = core::make_result_info(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "bad_ipc_payload");
                callback(id, &bad, nullptr, context);
            }
        }, false, false);
    OPENSSL_cleanse(wire.data(), wire.size());
    return error;
}

rs_error_t IpcSessionClient::select_guard_method(const std::string& challenge, rs_guard_method_t method) {
    if (destroying_.load(std::memory_order_acquire) || !client_) return RS_ERR_NOT_INITIALIZED;
    if (auth_request_id_.load(std::memory_order_acquire) == RS_REQUEST_ID_INVALID) return RS_ERR_AUTH_REQUIRED;
    {
        // A synchronous RPC cannot run on the channel callback thread.
        std::lock_guard lock(cb_mutex_);
        if (active_callback_threads_.count(std::this_thread::get_id())) return RS_ERR_BUSY;
    }
    BinaryWriter w;
    w.write_str(challenge);
    w.write_u32(method);
    auto done = std::make_shared<std::promise<rs_error_t>>();
    auto result = done->get_future();
    const auto id = client_->send_request(static_cast<uint32_t>(IpcMsgType::AuthSelectGuard), w.data(),
        [done](const rs_result_info_t& status, std::vector<uint8_t>&&) { done->set_value(status.error); },
        std::chrono::seconds(5));
    if (id == 0) return RS_ERR_DISCONNECTED;
    if (result.wait_for(std::chrono::seconds(6)) != std::future_status::ready) return RS_ERR_TIMEOUT;
    return result.get();
}

rs_error_t IpcSessionClient::submit_guard_code(
    const std::string& challenge, const std::string& code, rs_request_id_t* out, rs_status_callback_t callback, void* context) {
    if (!callback) return RS_ERR_INVALID_ARG;
    BinaryWriter w;
    w.write_str(challenge);
    w.write_str(code);
    auto wire = w.take();
    const auto error = submit_status(IpcMsgType::AuthSubmitGuard, wire, out, callback, context, false);
    OPENSSL_cleanse(wire.data(), wire.size());
    return error;
}

rs_error_t IpcSessionClient::submit_connection(IpcMsgType type, std::span<const uint8_t> payload,
    rs_request_id_t* out, rs_connect_callback_t callback, void* context) {
    if (!callback) return RS_ERR_INVALID_ARG;
    return submit_request(type, payload, out,
        [callback, context](auto id, const auto& status, auto bytes, bool) {
            if (status.error != RS_OK) {
                callback(id, &status, nullptr, false, context);
                return;
            }
            bool has_account = false, already_connected = false;
            rs_account_info_t account{};
            if (decode_auth_outcome(bytes, has_account, account, &already_connected)) {
                callback(id, &status, has_account ? &account : nullptr, already_connected, context);
            } else {
                const auto bad = core::make_result_info(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "bad_ipc_payload");
                callback(id, &bad, nullptr, false, context);
            }
        }, false, false);
}

rs_error_t IpcSessionClient::connect_with_token(
    const std::string& username, core::SecretBuffer token, uint32_t login, uint32_t flags,
    rs_request_id_t* out, rs_connect_callback_t callback, void* context) {
    if (!callback || username.empty() || token.empty()) return RS_ERR_INVALID_ARG;
    BinaryWriter w;
    w.write_str(username);
    w.write_str(token.as_string_view());
    token.clear();
    w.write_u32(login);
    w.write_u32(flags);
    auto wire = w.take();
    const auto error = submit_connection(IpcMsgType::SessionConnect, wire, out, callback, context);
    OPENSSL_cleanse(wire.data(), wire.size());
    return error;
}

rs_error_t IpcSessionClient::reconnect(rs_request_id_t* out, rs_connect_callback_t callback, void* context) {
    return submit_connection(IpcMsgType::SessionReconnect, {}, out, callback, context);
}

rs_error_t IpcSessionClient::submit_status(IpcMsgType type, std::span<const uint8_t> payload,
    rs_request_id_t* out, rs_status_callback_t callback, void* context, bool epoch_bound) {
    if (!callback) return RS_ERR_INVALID_ARG;
    return submit_request(type, payload, out,
        [callback, context](auto id, const auto& status, auto bytes, bool) {
            if (status.error == RS_OK && !bytes.empty()) {
                const auto bad = core::make_result_info(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "bad_ipc_payload");
                callback(id, &bad, context);
            } else {
                callback(id, &status, context);
            }
        }, false, epoch_bound);
}

rs_error_t IpcSessionClient::go_offline(rs_request_id_t* out, rs_status_callback_t callback, void* context) {
    return submit_status(IpcMsgType::SessionGoOffline, {}, out, callback, context, false);
}

rs_error_t IpcSessionClient::logout(bool forget, rs_request_id_t* out, rs_status_callback_t callback, void* context) {
    BinaryWriter w;
    w.write_bool(forget);
    return submit_status(IpcMsgType::SessionLogout, w.data(), out, callback, context, false);
}

rs_error_t IpcSessionClient::fetch_library(
    bool paged, bool include_free_sub, bool include_played_free_games, uint32_t page_size,
    std::string language, rs_request_id_t* out, rs_library_callback_t callback, void* context) {
    if (!callback || language.size() > 32 || language.find('\0') != language.npos) return RS_ERR_INVALID_ARG;
    const bool extended = (features_ & kIpcFeatureLibraryStream) != 0;
    BinaryWriter w;
    if (extended) w.write_bool(paged);
    w.write_bool(include_free_sub);
    w.write_bool(include_played_free_games);
    w.write_u32(page_size);
    w.write_str(language);
    return submit_request(extended ? IpcMsgType::LibraryFetchStream : IpcMsgType::LibraryFetch,
        w.data(), out,
        [extended, callback, context, count = 0u, total = 0u, index = 0u, valid = true]
        (auto id, const auto& status, auto bytes, bool final) mutable {
            if (status.error != RS_OK) {
                callback(id, &status, nullptr, context);
                return;
            }
            std::vector<GamePlans> plans;
            auto release = [](rs_library_snapshot_t* snapshot) {
                for (uint32_t g = 0; g < snapshot->game_count; ++g) {
                    snapshot->games[g].windows_size_overview = nullptr;
                    snapshot->games[g].macos_size_overview = nullptr;
                }
                session::ProfileSession::free_library_snapshot(snapshot);
            };
            std::unique_ptr<rs_library_snapshot_t, decltype(release)> snapshot(
                decode_library_snapshot(bytes, extended ? &plans : nullptr), release);
            if (index == 0 && snapshot) total = snapshot->total_games;
            valid = valid && snapshot && snapshot->page_index == index &&
                snapshot->is_final_page == final && snapshot->total_games == total &&
                snapshot->game_count <= total - count;
            if (valid) {
                count += snapshot->game_count;
                ++index;
                valid = !final || count == total;
            }
            if (valid) {
                callback(id, &status, snapshot.get(), context);
            } else if (final) {
                const auto error = core::make_result_info(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "bad_ipc_library_page");
                callback(id, &error, nullptr, context);
            }
        }, extended && paged, true);
}

rs_error_t IpcSessionClient::fetch_friends(
    uint32_t offset, uint32_t limit, rs_request_id_t* out, rs_friends_callback_t callback, void* context) {
    if (!callback) return RS_ERR_INVALID_ARG;
    BinaryWriter w;
    w.write_u32(offset);
    w.write_u32(limit);
    return submit_request(IpcMsgType::FriendsFetch, w.data(), out,
        [callback, context](auto id, const auto& status, auto bytes, bool) {
            if (status.error != RS_OK) {
                callback(id, &status, nullptr, context);
                return;
            }
            std::unique_ptr<rs_friends_snapshot_t, decltype(&session::ProfileSession::free_friends_snapshot)>
                snapshot(decode_friends_snapshot(bytes), session::ProfileSession::free_friends_snapshot);
            if (snapshot) {
                callback(id, &status, snapshot.get(), context);
            } else {
                const auto bad = core::make_result_info(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "bad_ipc_payload");
                callback(id, &bad, nullptr, context);
            }
        }, false, true);
}

rs_error_t IpcSessionClient::set_presence(
    rs_persona_state_t persona, rs_request_id_t* out, rs_status_callback_t callback, void* context) {
    BinaryWriter w;
    w.write_u32(persona);
    return submit_status(IpcMsgType::SocialSetPresence, w.data(), out, callback, context, true);
}
} // namespace readysteam::transport::ipc
