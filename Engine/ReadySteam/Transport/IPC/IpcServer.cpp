// SPDX-License-Identifier: GPL-3.0-only
#include "IpcServer.hpp"

#include <openssl/crypto.h>

#include "Core/ErrorMapping.hpp"

#include <algorithm>
#include <cerrno>

#if defined(__APPLE__)
#  include "Darwin/DarwinUds.hpp"
#  include <fcntl.h>
#  include <poll.h>
#  include <unistd.h>
#elif defined(__linux__)
#  include "Linux/LinuxUds.hpp"
#  include <fcntl.h>
#  include <poll.h>
#  include <unistd.h>
#elif defined(_WIN32)
#  include "Windows/WindowsPipe.hpp"
#endif

namespace readysteam::transport::ipc {

IpcRequestContext::IpcRequestContext(
    uint64_t request_id,
    uint32_t msg_type,
    uint64_t session_epoch,
    std::array<uint8_t, 16> profile_uuid,
    std::vector<uint8_t> payload,
    ReplyFn reply_fn)
    : request_id_(request_id),
      msg_type_(msg_type),
      session_epoch_(session_epoch),
      profile_uuid_(profile_uuid),
      payload_(std::move(payload)),
      reply_fn_(std::move(reply_fn)) {}

IpcRequestContext::~IpcRequestContext() {
    clear_payload();
}

void IpcRequestContext::clear_payload() noexcept {
    if (!payload_.empty()) OPENSSL_cleanse(payload_.data(), payload_.size());
    payload_.clear();
}

void IpcRequestContext::set_cancel_handler(std::function<void()> on_cancel) {
    std::function<void()> invoke;
    {
        std::lock_guard lock(cancel_mutex_);
        if (cancelled_.load(std::memory_order_acquire)) invoke = std::move(on_cancel);
        else on_cancel_ = std::move(on_cancel);
    }
    if (invoke) {
        try { invoke(); } catch (...) {}
    }
}

void IpcRequestContext::mark_cancelled() noexcept {
    std::function<void()> invoke;
    {
        std::lock_guard lock(cancel_mutex_);
        if (cancelled_.exchange(true, std::memory_order_acq_rel)) return;
        invoke = std::move(on_cancel_);
    }
    if (invoke) {
        try { invoke(); } catch (...) {}
    }
}

bool IpcRequestContext::reply_part(std::span<const uint8_t> response_payload) {
    std::lock_guard lock(reply_mutex_);
    if (is_cancelled() || is_replied() || !reply_fn_ || response_payload.size() > kIpcMaxPayloadBytes) {
        return false;
    }
    return reply_fn_(msg_type_, kIpcFlagResponse | kIpcFlagMore, response_payload);
}

bool IpcRequestContext::reply(std::span<const uint8_t> response_payload, uint32_t reply_msg_type) {
    if (response_payload.size() > kIpcMaxPayloadBytes) {
        return reply_error(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "ipc_payload_too_large");
    }
    std::lock_guard lock(reply_mutex_);
    if (replied_.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }
    if (!reply_fn_) {
        return false;
    }
    const uint32_t effective_type = (reply_msg_type != 0) ? reply_msg_type : msg_type_;
    return reply_fn_(effective_type, kIpcFlagResponse, response_payload);
}

bool IpcRequestContext::reply_error(
    rs_error_t error,
    uint32_t steam_eresult,
    rs_failure_reason_t reason,
    uint32_t retry_after_sec,
    std::string_view detail_code) {
    std::lock_guard lock(reply_mutex_);
    if (replied_.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }
    if (!reply_fn_) {
        return false;
    }
    IpcErrorPayload err;
    err.error = error;
    err.steam_eresult = steam_eresult;
    err.reason_enum = reason;
    err.retry_after_sec = retry_after_sec;
    err.detail_code = std::string(detail_code);
    const std::vector<uint8_t> encoded = IpcProtocol::encode_error_payload(err);
    return reply_fn_(msg_type_, static_cast<uint16_t>(kIpcFlagResponse | kIpcFlagError), encoded);
}

IpcServer::IpcServer(IpcServerConfig config)
    : config_(config),
      session_epoch_(std::make_shared<std::atomic<uint64_t>>(
          config.initial_session_epoch > 0 ? config.initial_session_epoch : 1)) {}

IpcServer::~IpcServer() {
    stop();
}

void IpcServer::set_request_handler(RequestHandler handler) {
    std::lock_guard<std::mutex> lock(handler_mutex_);
    request_handler_ = std::move(handler);
}

bool IpcServer::start_listen(const std::string& endpoint_path) {
    if (endpoint_path.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(listen_mutex_);
    if (accept_thread_.joinable()) {
        return false;
    }
    stopping_.store(false, std::memory_order_release);
    endpoint_path_ = endpoint_path;

#if defined(__APPLE__)
    listen_fd_ = platform::darwin::DarwinUds::listen_socket(endpoint_path_);
    if (listen_fd_ < 0) {
        return false;
    }
    if (::pipe(accept_wake_pipe_) == 0) {
        platform::darwin::DarwinUds::set_cloexec(accept_wake_pipe_[0]);
        platform::darwin::DarwinUds::set_cloexec(accept_wake_pipe_[1]);
        platform::darwin::DarwinUds::set_nonblocking(accept_wake_pipe_[0], true);
        platform::darwin::DarwinUds::set_nonblocking(accept_wake_pipe_[1], true);
    }
#elif defined(__linux__)
    listen_fd_ = platform::linux_os::LinuxUds::listen_socket(endpoint_path_);
    if (listen_fd_ < 0) {
        return false;
    }
    if (::pipe2(accept_wake_pipe_, O_CLOEXEC | O_NONBLOCK) != 0) {
        accept_wake_pipe_[0] = -1;
        accept_wake_pipe_[1] = -1;
    }
#elif defined(_WIN32)
    pipe_listening_.store(true, std::memory_order_release);
#endif

    accept_thread_ = std::thread([this]() {
        accept_loop();
    });
    return true;
}

bool IpcServer::attach_transport(std::shared_ptr<IpcTransport> transport) {
    if (!transport || !transport->is_open() || stopping_.load(std::memory_order_acquire)) {
        return false;
    }

    IpcChannelConfig ch_cfg;
    ch_cfg.session_secret = config_.session_secret;
    ch_cfg.expected_profile_uuid = config_.profile_uuid;
    // Let IpcServer::handle_frame enforce UUID & epoch so it can return explicit error responses
    // on request frames without echoing untrusted bytes.
    ch_cfg.enforce_profile_uuid = false;
    ch_cfg.min_session_epoch = 0;

    auto conn = std::make_shared<ClientConnection>();
    conn->id = next_conn_id_.fetch_add(1, std::memory_order_relaxed);
    conn->channel = std::make_shared<IpcChannel>(std::move(transport), ch_cfg);

    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        if (stopping_.load(std::memory_order_acquire)) {
            return false;
        }
        clients_[conn->id] = conn;
    }

    const uint64_t conn_id = conn->id;
    const bool started = conn->channel->start(
        [this, conn](IpcFrame&& frame) {
            handle_frame(conn, std::move(frame));
        },
        [this, conn_id](rs_error_t reason) {
            handle_client_closed(conn_id, reason);
        });

    if (!started) {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        clients_.erase(conn_id);
        return false;
    }
    return true;
}

size_t IpcServer::send_event(uint32_t msg_type, std::span<const uint8_t> payload, uint64_t event_epoch) {
    if (payload.size() > kIpcMaxPayloadBytes) {
        return 0;
    }

    std::vector<std::shared_ptr<ClientConnection>> snapshot;
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        snapshot.reserve(clients_.size());
        for (const auto& [id, conn] : clients_) {
            snapshot.push_back(conn);
        }
    }

    IpcFrameHeader hdr;
    hdr.magic = kIpcMagic;
    hdr.protocol_version = kIpcProtocolVersion;
    hdr.flags = kIpcFlagEvent;
    hdr.msg_type = msg_type;
    hdr.payload_length = static_cast<uint32_t>(payload.size());
    hdr.request_id = 0;
    hdr.session_epoch = event_epoch ? event_epoch : current_session_epoch();
    hdr.profile_uuid = config_.profile_uuid;

    size_t sent_count = 0;
    for (const auto& conn : snapshot) {
        if (conn && conn->channel && conn->channel->send_frame(hdr, payload)) {
            ++sent_count;
        }
    }
    return sent_count;
}

void IpcServer::update_session_epoch(uint64_t next_epoch) noexcept {
    uint64_t cur = session_epoch_->load(std::memory_order_acquire);
    while (next_epoch > cur &&
           !session_epoch_->compare_exchange_weak(
               cur, next_epoch, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
}

uint64_t IpcServer::current_session_epoch() const noexcept {
    return session_epoch_->load(std::memory_order_acquire);
}

size_t IpcServer::client_count() const {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    return clients_.size();
}

uint64_t IpcServer::rejected_uuid_count() const noexcept {
    return rejected_uuid_count_.load(std::memory_order_acquire);
}

uint64_t IpcServer::rejected_epoch_count() const noexcept {
    return rejected_epoch_count_.load(std::memory_order_acquire);
}

uint64_t IpcServer::protocol_error_count() const noexcept {
    return protocol_error_count_.load(std::memory_order_acquire);
}

void IpcServer::stop() noexcept {
    stopping_.store(true, std::memory_order_release);

    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(listen_mutex_);
#if !defined(_WIN32)
        if (accept_wake_pipe_[1] >= 0) {
            const uint8_t b = 1;
            const ssize_t ignored = ::write(accept_wake_pipe_[1], &b, 1);
            (void)ignored;
        }
#else
        pipe_listening_.store(false, std::memory_order_release);
#endif
        if (accept_thread_.joinable()) {
            to_join = std::move(accept_thread_);
        }
    }

    if (to_join.joinable()) {
        to_join.join();
    }

#if !defined(_WIN32)
    {
        std::lock_guard<std::mutex> lock(listen_mutex_);
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
        if (accept_wake_pipe_[0] >= 0) {
            ::close(accept_wake_pipe_[0]);
            accept_wake_pipe_[0] = -1;
        }
        if (accept_wake_pipe_[1] >= 0) {
            ::close(accept_wake_pipe_[1]);
            accept_wake_pipe_[1] = -1;
        }
        if (!endpoint_path_.empty()) {
            ::unlink(endpoint_path_.c_str());
            endpoint_path_.clear();
        }
    }
#endif

    std::vector<std::shared_ptr<ClientConnection>> snapshot;
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        snapshot.reserve(clients_.size());
        for (auto& [id, conn] : clients_) {
            snapshot.push_back(std::move(conn));
        }
        clients_.clear();
    }

    for (const auto& conn : snapshot) {
        if (!conn) {
            continue;
        }
        std::vector<std::shared_ptr<IpcRequestContext>> pending;
        {
            std::lock_guard<std::mutex> rlock(conn->requests_mutex);
            for (auto& [rid, ctx] : conn->active_requests) {
                pending.push_back(std::move(ctx));
            }
            conn->active_requests.clear();
        }
        for (const auto& ctx : pending) {
            if (ctx) {
                ctx->mark_cancelled();
            }
        }
        if (conn->channel) {
            conn->channel->close();
        }
    }
}

void IpcServer::accept_loop() {
#if defined(__APPLE__) || defined(__linux__)
    while (!stopping_.load(std::memory_order_acquire)) {
        struct pollfd pfds[2]{};
        pfds[0].fd = listen_fd_;
        pfds[0].events = POLLIN;
        nfds_t nfds = 1;
        if (accept_wake_pipe_[0] >= 0) {
            pfds[1].fd = accept_wake_pipe_[0];
            pfds[1].events = POLLIN;
            nfds = 2;
        }

        const int pr = ::poll(pfds, nfds, -1);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (stopping_.load(std::memory_order_acquire)) {
            break;
        }
        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) != 0) {
            break;
        }
        if ((pfds[0].revents & POLLIN) != 0) {
#  if defined(__APPLE__)
            const int client_fd = platform::darwin::DarwinUds::accept_client(
                listen_fd_, config_.require_same_uid);
#  else
            const int client_fd = platform::linux_os::LinuxUds::accept_client(
                listen_fd_, config_.require_same_uid);
#  endif
            if (client_fd >= 0) {
                auto transport = std::make_shared<PosixFdTransport>(client_fd, true);
                if (!attach_transport(std::move(transport))) {
                    // PosixFdTransport destructor or close already cleans up if attach failed
                }
            }
        }
    }
#elif defined(_WIN32)
    bool first = true;
    while (!stopping_.load(std::memory_order_acquire)) {
        auto h = platform::windows::WindowsPipe::create_server_pipe(
            endpoint_path_, 65536, first);
        first = false;
        if (h == platform::windows::WindowsPipe::kInvalidHandle) {
            break;
        }

        bool connected = false;
        while (!stopping_.load(std::memory_order_acquire)) {
            if (platform::windows::WindowsPipe::wait_for_client(
                    h, std::chrono::milliseconds(150))) {
                connected = true;
                break;
            }
        }
        if (!connected || stopping_.load(std::memory_order_acquire)) {
            platform::windows::WindowsPipe::close_handle(h);
            break;
        }

        auto transport = std::make_shared<WindowsPipeTransport>(h, h, true);
        if (!attach_transport(std::move(transport))) {
            break;
        }
    }
#endif
}

void IpcServer::send_error_reply(
    const std::shared_ptr<ClientConnection>& conn,
    uint64_t request_id,
    uint32_t msg_type,
    rs_error_t error,
    std::string_view detail_code) {
    if (!conn || !conn->channel || request_id == 0) {
        return;
    }

    IpcErrorPayload err;
    err.error = error;
    err.detail_code = std::string(detail_code);
    const std::vector<uint8_t> payload = IpcProtocol::encode_error_payload(err);

    IpcFrameHeader hdr;
    hdr.magic = kIpcMagic;
    hdr.protocol_version = kIpcProtocolVersion;
    hdr.flags = static_cast<uint16_t>(kIpcFlagResponse | kIpcFlagError);
    hdr.msg_type = msg_type;
    hdr.payload_length = static_cast<uint32_t>(payload.size());
    hdr.request_id = request_id;
    hdr.session_epoch = session_epoch_->load(std::memory_order_acquire);
    hdr.profile_uuid = config_.profile_uuid;

    conn->channel->send_frame(hdr, payload);
}

void IpcServer::handle_frame(const std::shared_ptr<ClientConnection>& conn, IpcFrame&& frame) {
    if (!conn) {
        return;
    }

    if (config_.enforce_profile_uuid &&
        frame.header.profile_uuid != config_.profile_uuid) {
        rejected_uuid_count_.fetch_add(1, std::memory_order_relaxed);
        if (!frame.header.is_response() && !frame.header.is_event() && frame.header.request_id != 0) {
            send_error_reply(
                conn,
                frame.header.request_id,
                frame.header.msg_type,
                RS_ERR_PROFILE_ISOLATION,
                "profile_uuid_mismatch");
        }
        return;
    }

    const uint64_t min_epoch = session_epoch_->load(std::memory_order_acquire);
    if (frame.header.session_epoch < min_epoch) {
        rejected_epoch_count_.fetch_add(1, std::memory_order_relaxed);
        if (!frame.header.is_response() && !frame.header.is_event() && frame.header.request_id != 0) {
            send_error_reply(
                conn,
                frame.header.request_id,
                frame.header.msg_type,
                RS_ERR_PROTOCOL,
                "stale_session_epoch");
        }
        return;
    }

    if (frame.header.msg_type == MSG_CANCEL) {
        uint64_t target_req_id = 0;
        if (!IpcProtocol::decode_cancel_payload(frame.payload, target_req_id)) {
            return;
        }
        std::shared_ptr<IpcRequestContext> target;
        {
            std::lock_guard<std::mutex> lock(conn->requests_mutex);
            auto it = conn->active_requests.find(target_req_id);
            if (it != conn->active_requests.end()) {
                target = it->second;
            }
        }
        if (target) {
            target->mark_cancelled();
        }
        return;
    }

    if (frame.header.is_response() || frame.header.is_event()) {
        return;
    }

    if (frame.header.msg_type == static_cast<uint32_t>(IpcMsgType::Ping)) {
        IpcFrameHeader pong_hdr;
        pong_hdr.magic = kIpcMagic;
        pong_hdr.protocol_version = kIpcProtocolVersion;
        pong_hdr.flags = kIpcFlagResponse;
        pong_hdr.msg_type = static_cast<uint32_t>(IpcMsgType::Pong);
        pong_hdr.payload_length = static_cast<uint32_t>(frame.payload.size());
        pong_hdr.request_id = frame.header.request_id;
        pong_hdr.session_epoch = min_epoch;
        pong_hdr.profile_uuid = config_.profile_uuid;
        conn->channel->send_frame(pong_hdr, frame.payload);
        return;
    }

    RequestHandler handler;
    {
        std::lock_guard<std::mutex> lock(handler_mutex_);
        handler = request_handler_;
    }

    const uint64_t req_id = frame.header.request_id;
    std::weak_ptr<ClientConnection> weak_conn = conn;
    auto reply_fn = [epoch = session_epoch_, profile = config_.profile_uuid, weak_conn, req_id](
                        uint32_t msg_type,
                        uint16_t flags,
                        std::span<const uint8_t> payload) -> bool {
        auto locked = weak_conn.lock();
        if (!locked || !locked->channel) {
            return false;
        }
        if ((flags & kIpcFlagMore) == 0) {
            std::lock_guard<std::mutex> rlock(locked->requests_mutex);
            locked->active_requests.erase(req_id);
        }
        IpcFrameHeader hdr;
        hdr.magic = kIpcMagic;
        hdr.protocol_version = kIpcProtocolVersion;
        hdr.flags = flags;
        hdr.msg_type = msg_type;
        hdr.payload_length = static_cast<uint32_t>(payload.size());
        hdr.request_id = req_id;
        hdr.session_epoch = epoch->load(std::memory_order_acquire);
        hdr.profile_uuid = profile;
        return locked->channel->send_frame(hdr, payload);
    };

    auto ctx = std::make_shared<IpcRequestContext>(
        req_id,
        frame.header.msg_type,
        frame.header.session_epoch,
        frame.header.profile_uuid,
        std::move(frame.payload),
        std::move(reply_fn));

    if (!handler) {
        ctx->reply_error(RS_ERR_NOT_IMPLEMENTED, 0, RS_FAIL_REASON_NONE, 0, "no_handler");
        return;
    }

    if (req_id != 0) {
        std::lock_guard<std::mutex> rlock(conn->requests_mutex);
        conn->active_requests[req_id] = ctx;
    }

    try {
        handler(ctx);
    } catch (...) {
        ctx->reply_error(RS_ERR_INTERNAL, 0, RS_FAIL_REASON_NONE, 0, "handler_exception");
    }
}

void IpcServer::handle_client_closed(uint64_t conn_id, rs_error_t reason) {
    if (reason == RS_ERR_PROTOCOL) {
        protocol_error_count_.fetch_add(1, std::memory_order_relaxed);
    }

    std::shared_ptr<ClientConnection> conn;
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        auto it = clients_.find(conn_id);
        if (it != clients_.end()) {
            conn = std::move(it->second);
            clients_.erase(it);
        }
    }

    if (conn) {
        std::vector<std::shared_ptr<IpcRequestContext>> pending;
        {
            std::lock_guard<std::mutex> rlock(conn->requests_mutex);
            for (auto& [rid, ctx] : conn->active_requests) {
                pending.push_back(std::move(ctx));
            }
            conn->active_requests.clear();
        }
        for (const auto& ctx : pending) {
            if (ctx) {
                ctx->mark_cancelled();
            }
        }
    }
}

} // namespace readysteam::transport::ipc
