// SPDX-License-Identifier: GPL-3.0-only
#include "Networking/SteamCMClient.hpp"

#if defined(__APPLE__)
#  include "Darwin/DarwinTlsTrust.hpp"
#endif

#include "steammessages_clientserver_login.pb.h"

#include <algorithm>
#include <vector>

namespace readysteam::networking {

namespace {

constexpr std::chrono::seconds kCloseHandshakeTimeout(3);
constexpr std::chrono::seconds kMinHeartbeatInterval(10);
constexpr std::chrono::seconds kMaxHeartbeatInterval(60);

} // namespace

SteamCMClient::SteamCMClient(const core::Logger* logger, CMDirectory* directory)
    : logger_(logger),
      owned_directory_(directory ? nullptr : std::make_unique<CMDirectory>(logger)),
      directory_(directory ? directory : owned_directory_.get()) {
    timer_thread_ = std::thread(&SteamCMClient::timer_loop, this);
}

SteamCMClient::~SteamCMClient() {
    disconnect(true);
    {
        std::lock_guard<std::mutex> lock(timer_mutex_);
        timer_stop_ = true;
        timer_cv_.notify_all();
    }
    if (timer_thread_.joinable()) {
        timer_thread_.join();
    }
    set_callbacks({});
}

void SteamCMClient::set_callbacks(Callbacks callbacks) {
    std::lock_guard<std::mutex> lock(cb_mutex_);
    callbacks_ = std::move(callbacks);
}

std::string SteamCMClient::current_endpoint() const {
    std::lock_guard<std::mutex> lock(ws_ptr_mutex_);
    return current_endpoint_;
}

void SteamCMClient::set_heartbeat_interval(std::chrono::seconds interval) {
    if (interval < kMinHeartbeatInterval) {
        interval = kMinHeartbeatInterval;
    } else if (interval > kMaxHeartbeatInterval) {
        interval = kMaxHeartbeatInterval;
    }
    std::lock_guard<std::mutex> lock(timer_mutex_);
    heartbeat_interval_ = interval;
    timer_cv_.notify_all();
}

std::chrono::seconds SteamCMClient::heartbeat_interval() const {
    std::lock_guard<std::mutex> lock(timer_mutex_);
    return heartbeat_interval_;
}

bool SteamCMClient::connect(std::chrono::milliseconds timeout, std::string override_wss_url) {
    std::unique_lock<std::mutex> lifecycle_lock(lifecycle_mutex_);

    cancel_connect_.store(false, std::memory_order_release);
    stop_socket_bounded();

    std::string endpoint_label;
    std::string wss_url;
    if (!override_wss_url.empty()) {
        wss_url = std::move(override_wss_url);
        endpoint_label = wss_url;
    } else {
        const auto candidate = directory_->next_endpoint(&cancel_connect_);
        if (!candidate.has_value()) {
            if (logger_) {
                logger_->error("SteamCMClient", "No CM WebSocket endpoints available");
            }
            return false;
        }
        endpoint_label = candidate->endpoint;
        wss_url = candidate->websocket_url();
    }

    if (cancel_connect_.load(std::memory_order_acquire)) {
        return false;
    }

    connected_.store(false, std::memory_order_release);
    user_initiated_close_.store(false, std::memory_order_release);
    disconnect_notified_.store(false, std::memory_order_release);
    steam_id_.store(0, std::memory_order_release);
    session_id_.store(0, std::memory_order_release);
    ws_thread_id_.store(std::thread::id{}, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lk(connect_mutex_);
        connect_finished_ = false;
        connect_ok_ = false;
    }
    {
        std::lock_guard<std::mutex> lk(close_mutex_);
        close_ack_ = false;
    }

    auto ws = std::make_shared<ix::WebSocket>();
    ws->setUrl(wss_url);
    ws->disableAutomaticReconnection();
    ws->disablePerMessageDeflate();
    ws->setHandshakeTimeout(static_cast<int>(std::max<long long>(1, timeout.count() / 1000)));

    ix::SocketTLSOptions tls_opts;
    tls_opts.tls = true;
#if defined(__APPLE__)
    const std::string& root_pems = platform::darwin::DarwinTlsTrust::system_root_pems();
    if (!root_pems.empty()) {
        tls_opts.caFile = root_pems;
    }
#endif
    ws->setTLSOptions(tls_opts);

    ws->setOnMessageCallback([this](const ix::WebSocketMessagePtr& msg) {
        handle_ws_message(msg);
    });

    {
        std::lock_guard<std::mutex> lk(ws_ptr_mutex_);
        current_endpoint_ = endpoint_label;
        ws_ = ws;
    }

    ws->start();

    bool ok = false;
    {
        std::unique_lock<std::mutex> lk(connect_mutex_);
        const bool signaled = connect_cv_.wait_for(lk, timeout, [this]() { return connect_finished_; });
        ok = signaled && connect_ok_;
    }

    if (!ok) {
        if (override_wss_url.empty() && !endpoint_label.empty()) {
            directory_->mark_bad(endpoint_label);
        }
        stop_socket_bounded();
        return false;
    }

    if (override_wss_url.empty() && !endpoint_label.empty()) {
        directory_->mark_good(endpoint_label);
    }
    return true;
}

void SteamCMClient::stop_socket_bounded() {
    std::shared_ptr<ix::WebSocket> ws_to_stop;
    {
        std::lock_guard<std::mutex> lk(ws_ptr_mutex_);
        ws_to_stop = std::move(ws_);
    }
    if (!ws_to_stop) {
        return;
    }

    {
        std::lock_guard<std::mutex> lk(timer_mutex_);
        heartbeat_active_ = false;
    }

    const bool called_from_ws_thread =
        (std::this_thread::get_id() == ws_thread_id_.load(std::memory_order_acquire));
    ws_to_stop->close(
        ix::WebSocketCloseConstants::kNormalClosureCode,
        ix::WebSocketCloseConstants::kNormalClosureMessage);

    if (called_from_ws_thread) {
        std::thread([ws = std::move(ws_to_stop)]() mutable {
            ws->stop();
        }).detach();
    } else {
        {
            std::unique_lock<std::mutex> lk(close_mutex_);
            close_cv_.wait_for(lk, kCloseHandshakeTimeout, [this]() { return close_ack_; });
        }
        ws_to_stop->stop();
    }

    connected_.store(false, std::memory_order_release);
    steam_id_.store(0, std::memory_order_release);
    session_id_.store(0, std::memory_order_release);
    job_registry_.cancel_all(protocol::JobStatus::Disconnected);
}

void SteamCMClient::disconnect(bool user_initiated) {
    cancel_connect_.store(true, std::memory_order_release);
    user_initiated_close_.store(user_initiated, std::memory_order_release);

    std::unique_lock<std::mutex> lifecycle_lock(lifecycle_mutex_, std::try_to_lock);
    if (!lifecycle_lock.owns_lock()) {
        {
            std::lock_guard<std::mutex> lk(connect_mutex_);
            connect_finished_ = true;
            connect_ok_ = false;
            connect_cv_.notify_all();
        }
        lifecycle_lock.lock();
    }

    const bool was_connected = connected_.load(std::memory_order_acquire);
    stop_socket_bounded();

    if (was_connected && !disconnect_notified_.exchange(true, std::memory_order_acq_rel)) {
        std::function<void(bool)> on_disc;
        {
            std::lock_guard<std::mutex> cb_lock(cb_mutex_);
            on_disc = callbacks_.on_disconnected;
        }
        if (on_disc) {
            try {
                on_disc(user_initiated);
            } catch (...) {
            }
        }
    }
}

void SteamCMClient::handle_ws_message(const ix::WebSocketMessagePtr& msg) {
    if (!msg) {
        return;
    }
    ws_thread_id_.store(std::this_thread::get_id(), std::memory_order_release);

    switch (msg->type) {
        case ix::WebSocketMessageType::Open: {
            connected_.store(true, std::memory_order_release);
            send_client_hello();

            {
                std::lock_guard<std::mutex> lk(timer_mutex_);
                heartbeat_active_ = true;
                last_heartbeat_sent_ = std::chrono::steady_clock::now();
                timer_cv_.notify_all();
            }

            {
                std::lock_guard<std::mutex> lk(connect_mutex_);
                connect_finished_ = true;
                connect_ok_ = true;
                connect_cv_.notify_all();
            }

            std::function<void()> on_conn;
            {
                std::lock_guard<std::mutex> cb_lock(cb_mutex_);
                on_conn = callbacks_.on_connected;
            }
            if (on_conn) {
                try {
                    on_conn();
                } catch (...) {
                }
            }
            break;
        }

        case ix::WebSocketMessageType::Message: {
            if (!msg->binary) {
                break;
            }
            protocol::DecodedPacket pkt;
            const auto span = std::span<const uint8_t>(
                reinterpret_cast<const uint8_t*>(msg->str.data()),
                msg->str.size());
            if (!protocol::decode_packet(span, pkt)) {
                if (logger_) {
                    logger_->warn("SteamCMClient", "Failed to decode inbound Steam CM packet");
                }
                break;
            }

            if (pkt.emsg == protocol::EMsg::Multi) {
                const bool ok = protocol::expand_multi_packet(pkt, [this](protocol::DecodedPacket&& inner) {
                    dispatch_decoded_packet(std::move(inner));
                    return true;
                });
                if (!ok && logger_) {
                    logger_->warn("SteamCMClient", "Failed to expand inbound EMsg::Multi packet");
                }
            } else {
                dispatch_decoded_packet(std::move(pkt));
            }
            break;
        }

        case ix::WebSocketMessageType::Close:
        case ix::WebSocketMessageType::Error: {
            if (msg->type == ix::WebSocketMessageType::Error && logger_) {
                logger_->warn("SteamCMClient", "WebSocket transport error: " + msg->errorInfo.reason);
            }
            {
                std::lock_guard<std::mutex> lk(close_mutex_);
                close_ack_ = true;
                close_cv_.notify_all();
            }
            {
                std::lock_guard<std::mutex> lk(connect_mutex_);
                if (!connect_finished_) {
                    connect_finished_ = true;
                    connect_ok_ = false;
                    connect_cv_.notify_all();
                }
            }

            const bool was_connected = connected_.exchange(false, std::memory_order_acq_rel);
            {
                std::lock_guard<std::mutex> lk(timer_mutex_);
                heartbeat_active_ = false;
            }
            steam_id_.store(0, std::memory_order_release);
            session_id_.store(0, std::memory_order_release);
            job_registry_.cancel_all(protocol::JobStatus::Disconnected);

            if (was_connected && !disconnect_notified_.exchange(true, std::memory_order_acq_rel)) {
                const bool user_init = user_initiated_close_.load(std::memory_order_acquire);
                std::function<void(bool)> on_disc;
                {
                    std::lock_guard<std::mutex> cb_lock(cb_mutex_);
                    on_disc = callbacks_.on_disconnected;
                }
                if (on_disc) {
                    try {
                        on_disc(user_init);
                    } catch (...) {
                    }
                }
            }
            break;
        }

        default:
            break;
    }
}

void SteamCMClient::dispatch_decoded_packet(protocol::DecodedPacket&& pkt) {
    switch (pkt.emsg) {
        case protocol::EMsg::JobHeartbeat:
            job_registry_.heartbeat(pkt.target_job_id);
            return;

        case protocol::EMsg::DestJobFailed:
            job_registry_.fail(pkt.target_job_id);
            return;

        case protocol::EMsg::ClientLogOnResponse:
            if (pkt.is_proto) {
                CMsgClientLogonResponse resp;
                if (resp.ParseFromArray(pkt.body.data(), static_cast<int>(pkt.body.size()))) {
                    if (resp.eresult() == 1) {
                        if (pkt.proto_header.has_steamid()) {
                            steam_id_.store(pkt.proto_header.steamid(), std::memory_order_release);
                        }
                        if (pkt.proto_header.has_client_sessionid()) {
                            session_id_.store(pkt.proto_header.client_sessionid(), std::memory_order_release);
                        }
                        const int hb = resp.has_legacy_out_of_game_heartbeat_seconds()
                            ? resp.legacy_out_of_game_heartbeat_seconds()
                            : (resp.has_heartbeat_seconds() ? resp.heartbeat_seconds() : 15);
                        if (hb > 0) {
                            set_heartbeat_interval(std::chrono::seconds(hb));
                        }
                    }
                }
            }
            break;

        case protocol::EMsg::ClientLoggedOff:
            steam_id_.store(0, std::memory_order_release);
            session_id_.store(0, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(timer_mutex_);
                heartbeat_active_ = false;
            }
            break;

        case protocol::EMsg::ClientServerUnavailable: {
            const std::string ep = current_endpoint();
            if (!ep.empty() && directory_) {
                directory_->mark_bad(ep);
            }
            break;
        }

        default:
            break;
    }

    if (pkt.target_job_id != protocol::kInvalidJobId) {
        if (job_registry_.complete(pkt.target_job_id, std::move(pkt))) {
            return;
        }
    }

    std::function<void(const protocol::DecodedPacket&)> on_pkt;
    {
        std::lock_guard<std::mutex> cb_lock(cb_mutex_);
        on_pkt = callbacks_.on_packet;
    }
    if (on_pkt) {
        try {
            on_pkt(pkt);
        } catch (...) {
        }
    }
}

void SteamCMClient::send_client_hello() {
    CMsgClientHello hello;
    hello.set_protocol_version(protocol::kCurrentProtocolVersion);

    std::vector<uint8_t> body(hello.ByteSizeLong());
    if (!body.empty()) {
        hello.SerializeWithCachedSizesToArray(body.data());
    }

    ::CMsgProtoBufHeader hdr;
    send_proto(protocol::EMsg::ClientHello, std::move(hdr), body);
}

void SteamCMClient::send_heartbeat_frame() {
    CMsgClientHeartBeat hb;
    std::vector<uint8_t> body(hb.ByteSizeLong());
    if (!body.empty()) {
        hb.SerializeWithCachedSizesToArray(body.data());
    }
    ::CMsgProtoBufHeader hdr;
    send_proto(protocol::EMsg::ClientHeartBeat, std::move(hdr), body);
}

bool SteamCMClient::send_raw(std::span<const uint8_t> frame) {
    if (!connected_.load(std::memory_order_acquire) || frame.empty()) {
        return false;
    }
    std::shared_ptr<ix::WebSocket> ws_ptr;
    {
        std::lock_guard<std::mutex> lk(ws_ptr_mutex_);
        ws_ptr = ws_;
    }
    if (!ws_ptr) {
        return false;
    }
    std::string payload(reinterpret_cast<const char*>(frame.data()), frame.size());
    const ix::WebSocketSendInfo info = ws_ptr->sendBinary(payload);
    return info.success;
}

bool SteamCMClient::send_proto(
    protocol::EMsg emsg,
    ::CMsgProtoBufHeader header,
    std::span<const uint8_t> body) {
    const uint64_t sid = steam_id_.load(std::memory_order_acquire);
    const int32_t sess = session_id_.load(std::memory_order_acquire);
    if (sid != 0 && !header.has_steamid()) {
        header.set_steamid(sid);
    }
    if (sess != 0 && !header.has_client_sessionid()) {
        header.set_client_sessionid(sess);
    }
    const auto frame = protocol::encode_proto_packet(emsg, header, body);
    return send_raw(frame);
}

bool SteamCMClient::send_extended(
    protocol::ExtendedClientMsgHdr header,
    std::span<const uint8_t> body) {
    const uint64_t sid = steam_id_.load(std::memory_order_acquire);
    const int32_t sess = session_id_.load(std::memory_order_acquire);
    if (header.steam_id == 0 && sid != 0) {
        header.steam_id = sid;
    }
    if (header.session_id == 0 && sess != 0) {
        header.session_id = sess;
    }
    const auto frame = protocol::encode_extended_packet(header, body);
    return send_raw(frame);
}

uint64_t SteamCMClient::send_proto_job(
    protocol::EMsg emsg,
    ::CMsgProtoBufHeader header,
    std::span<const uint8_t> body,
    protocol::JobRegistry::Callback callback,
    std::chrono::milliseconds timeout) {
    if (!connected_.load(std::memory_order_acquire) || !callback) {
        return protocol::kInvalidJobId;
    }
    const uint64_t job_id = job_id_gen_.next();
    header.set_jobid_source(job_id);
    if (!job_registry_.register_job(job_id, timeout, std::move(callback))) {
        return protocol::kInvalidJobId;
    }
    if (!send_proto(emsg, std::move(header), body)) {
        job_registry_.cancel(job_id);
        return protocol::kInvalidJobId;
    }
    return job_id;
}

uint64_t SteamCMClient::send_service_method(
    std::string_view method_name,
    std::span<const uint8_t> request_bytes,
    bool authed,
    protocol::JobRegistry::Callback callback,
    std::chrono::milliseconds timeout) {
    if (!connected_.load(std::memory_order_acquire) || method_name.empty()) {
        return protocol::kInvalidJobId;
    }

    const uint64_t sid = steam_id_.load(std::memory_order_acquire);
    const bool use_authed = authed && (sid != 0);
    const protocol::EMsg emsg = use_authed
        ? protocol::EMsg::ServiceMethodCallFromClient
        : protocol::EMsg::ServiceMethodCallFromClientNonAuthed;

    ::CMsgProtoBufHeader header;
    header.set_target_job_name(std::string(method_name));

    if (!callback) {
        return send_proto(emsg, std::move(header), request_bytes) ? 0u : protocol::kInvalidJobId;
    }

    return send_proto_job(emsg, std::move(header), request_bytes, std::move(callback), timeout);
}

bool SteamCMClient::cancel_job(uint64_t job_id) {
    return job_registry_.cancel(job_id);
}

void SteamCMClient::timer_loop() {
    while (true) {
        bool do_heartbeat = false;
        {
            std::unique_lock<std::mutex> lock(timer_mutex_);
            timer_cv_.wait_for(lock, std::chrono::seconds(1), [this]() { return timer_stop_; });
            if (timer_stop_) {
                break;
            }
            if (heartbeat_active_ && connected_.load(std::memory_order_acquire)) {
                const auto now = std::chrono::steady_clock::now();
                if ((now - last_heartbeat_sent_) >= heartbeat_interval_) {
                    last_heartbeat_sent_ = now;
                    do_heartbeat = true;
                }
            }
        }

        job_registry_.sweep_timeouts();
        if (do_heartbeat) {
            send_heartbeat_frame();
        }
    }
}

} // namespace readysteam::networking
