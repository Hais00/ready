// SPDX-License-Identifier: GPL-3.0-only
#include "IpcClient.hpp"

#include "Core/ErrorMapping.hpp"

#include <algorithm>

#if defined(__APPLE__)
#  include "Darwin/DarwinUds.hpp"
#elif defined(__linux__)
#  include "Linux/LinuxUds.hpp"
#elif defined(_WIN32)
#  include "Windows/WindowsPipe.hpp"
#endif

namespace readysteam::transport::ipc {

IpcClient::IpcClient(IpcClientConfig config)
    : config_(config),
      session_epoch_(config.session_epoch > 0 ? config.session_epoch : 1) {}

IpcClient::~IpcClient() {
    close();
}

void IpcClient::set_event_callback(EventCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    on_event_ = std::move(cb);
}

void IpcClient::set_disconnect_callback(DisconnectCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    on_disconnect_ = std::move(cb);
}

bool IpcClient::connect_endpoint(const std::string& endpoint_path) {
    if (endpoint_path.empty()) {
        return false;
    }

#if defined(__APPLE__)
    const int fd = platform::darwin::DarwinUds::connect_socket(
        endpoint_path, config_.require_same_uid);
    if (fd < 0) {
        return false;
    }
    return attach_transport(std::make_shared<PosixFdTransport>(fd, true));
#elif defined(__linux__)
    const int fd = platform::linux_os::LinuxUds::connect_socket(
        endpoint_path, config_.require_same_uid);
    if (fd < 0) {
        return false;
    }
    return attach_transport(std::make_shared<PosixFdTransport>(fd, true));
#elif defined(_WIN32)
    auto h = platform::windows::WindowsPipe::connect_client_pipe(
        endpoint_path, std::chrono::milliseconds(5000));
    if (h == platform::windows::WindowsPipe::kInvalidHandle) {
        return false;
    }
    return attach_transport(std::make_shared<WindowsPipeTransport>(h, h, true));
#else
    return false;
#endif
}

bool IpcClient::attach_transport(std::shared_ptr<IpcTransport> transport) {
    if (!transport || !transport->is_open()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(channel_mutex_);
    if (channel_) {
        return false;
    }

    local_close_.store(false, std::memory_order_release);
    stop_timeout_.store(false, std::memory_order_release);

    IpcChannelConfig ch_cfg;
    ch_cfg.session_secret = config_.session_secret;
    ch_cfg.expected_profile_uuid = config_.profile_uuid;
    ch_cfg.enforce_profile_uuid = config_.enforce_profile_uuid;
    ch_cfg.min_session_epoch = session_epoch_.load(std::memory_order_acquire);
    ch_cfg.close_on_policy_violation = false;

    channel_ = std::make_shared<IpcChannel>(std::move(transport), ch_cfg);
    connected_.store(true, std::memory_order_release);

    const bool started = channel_->start(
        [this](IpcFrame&& frame) {
            handle_frame(std::move(frame));
        },
        [this](rs_error_t reason) {
            handle_channel_closed(reason);
        });

    if (!started) {
        connected_.store(false, std::memory_order_release);
        channel_.reset();
        return false;
    }

    timeout_thread_ = std::thread([this]() {
        timeout_loop();
    });
    return true;
}

uint64_t IpcClient::send_request(
    uint32_t msg_type,
    std::span<const uint8_t> payload,
    ResponseCallback callback,
    std::chrono::milliseconds timeout) {
    return start_request(msg_type, payload,
        [callback = std::move(callback)](const auto& status, auto&& bytes, bool) {
            if (callback) callback(status, std::move(bytes));
        }, false, timeout);
}

uint64_t IpcClient::send_streaming_request(
    uint32_t msg_type, std::span<const uint8_t> payload, StreamCallback callback,
    std::chrono::milliseconds timeout) {
    return start_request(msg_type, payload, std::move(callback), true, timeout);
}

uint64_t IpcClient::start_request(
    uint32_t msg_type, std::span<const uint8_t> payload, StreamCallback callback, bool streaming,
    std::chrono::milliseconds timeout) {
    if (payload.size() > kIpcMaxPayloadBytes) {
        return 0;
    }

    std::shared_ptr<IpcChannel> ch;
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        ch = channel_;
    }
    if (!ch || !connected_.load(std::memory_order_acquire) || !ch->is_open()) {
        return 0;
    }

    const uint64_t req_id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
    const auto effective_timeout = (timeout.count() > 0)
        ? timeout
        : (config_.default_timeout.count() > 0 ? config_.default_timeout : std::chrono::seconds(30));

    {
        std::lock_guard<std::mutex> plock(pending_mutex_);
        if (!connected_.load(std::memory_order_acquire)) {
            return 0;
        }
        PendingRequest pending;
        pending.type = msg_type;
        pending.deadline = std::chrono::steady_clock::now() + effective_timeout;
        pending.delivery = std::make_shared<Delivery>(std::move(callback));
        pending.streaming = streaming;
        pending_.emplace(req_id, std::move(pending));
    }
    timeout_cv_.notify_one();

    IpcFrameHeader hdr;
    hdr.magic = kIpcMagic;
    hdr.protocol_version = kIpcProtocolVersion;
    hdr.flags = kIpcFlagNone;
    hdr.msg_type = msg_type;
    hdr.payload_length = static_cast<uint32_t>(payload.size());
    hdr.request_id = req_id;
    hdr.session_epoch = session_epoch_.load(std::memory_order_acquire);
    hdr.profile_uuid = config_.profile_uuid;

    if (!ch->send_frame(hdr, payload)) {
        std::lock_guard<std::mutex> plock(pending_mutex_);
        // The channel may close and resolve the callback before send_frame
        // returns. Report the allocated ID whenever delivery owns the request.
        return pending_.erase(req_id) != 0 ? 0 : req_id;
    }
    return req_id;
}

rs_error_t IpcClient::cancel_request(uint64_t request_id) {
    if (request_id == 0) {
        return RS_ERR_INVALID_ARG;
    }

    std::shared_ptr<Delivery> target;
    {
        std::lock_guard lock(pending_mutex_);
        const auto pending = pending_.find(request_id);
        if (pending == pending_.end()) return RS_OK;
        target = std::move(pending->second.delivery);
        pending_.erase(pending);
    }
    cancel_remote(request_id);
    deliver(target, core::make_result_info(RS_ERR_CANCELLED, 0, RS_FAIL_REASON_NONE, 0, "cancelled"), {});
    return RS_OK;
}

void IpcClient::cancel_remote(uint64_t request_id) {
    std::shared_ptr<IpcChannel> ch;
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        ch = channel_;
    }

    if (ch && ch->is_open()) {
        const std::vector<uint8_t> cancel_payload = IpcProtocol::encode_cancel_payload(request_id);
        IpcFrameHeader hdr;
        hdr.magic = kIpcMagic;
        hdr.protocol_version = kIpcProtocolVersion;
        hdr.flags = kIpcFlagNone;
        hdr.msg_type = MSG_CANCEL;
        hdr.payload_length = static_cast<uint32_t>(cancel_payload.size());
        hdr.request_id = next_request_id_.fetch_add(1, std::memory_order_relaxed);
        hdr.session_epoch = session_epoch_.load(std::memory_order_acquire);
        hdr.profile_uuid = config_.profile_uuid;
        ch->send_frame(hdr, cancel_payload);
    }

}

void IpcClient::deliver(const std::shared_ptr<Delivery>& target, const rs_result_info_t& result,
                        std::vector<uint8_t> payload, bool final) {
    std::lock_guard lock(target->mutex);
    if (target->terminal) return;
    if (final) target->terminal = true;
    if (!target->callback) return;
    try {
        target->callback(result, std::move(payload), final);
    } catch (...) {
    }
}

void IpcClient::update_session_epoch(uint64_t next_epoch) noexcept {
    uint64_t cur = session_epoch_.load(std::memory_order_acquire);
    while (next_epoch > cur &&
           !session_epoch_.compare_exchange_weak(
               cur, next_epoch, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
    std::shared_ptr<IpcChannel> ch;
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        ch = channel_;
    }
    if (ch) {
        ch->update_min_session_epoch(next_epoch);
    }
}

uint64_t IpcClient::session_epoch() const noexcept {
    return session_epoch_.load(std::memory_order_acquire);
}

bool IpcClient::is_connected() const noexcept {
    return connected_.load(std::memory_order_acquire);
}

size_t IpcClient::pending_count() const {
    std::lock_guard<std::mutex> plock(pending_mutex_);
    return pending_.size();
}

uint64_t IpcClient::rejected_uuid_count() const noexcept {
    std::lock_guard<std::mutex> lock(channel_mutex_);
    return channel_ ? channel_->rejected_uuid_count() : 0;
}

uint64_t IpcClient::rejected_epoch_count() const noexcept {
    std::lock_guard<std::mutex> lock(channel_mutex_);
    return channel_ ? channel_->rejected_epoch_count() : 0;
}

uint64_t IpcClient::protocol_error_count() const noexcept {
    std::lock_guard<std::mutex> lock(channel_mutex_);
    return channel_ ? channel_->protocol_error_count() : 0;
}

void IpcClient::close() noexcept {
    local_close_.store(true, std::memory_order_release);
    connected_.store(false, std::memory_order_release);
    stop_timeout_.store(true, std::memory_order_release);
    timeout_cv_.notify_all();

    std::shared_ptr<IpcChannel> ch;
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(channel_mutex_);
        ch = std::move(channel_);
        if (timeout_thread_.joinable()) {
            if (timeout_thread_.get_id() == std::this_thread::get_id()) {
                timeout_thread_.detach();
            } else {
                to_join = std::move(timeout_thread_);
            }
        }
    }

    if (ch) {
        ch->close();
    }
    if (to_join.joinable()) {
        to_join.join();
    }

    drain_pending(RS_ERR_CANCELLED, "client_closed");
}

void IpcClient::handle_frame(IpcFrame&& frame) {
    if (frame.header.is_event()) {
        EventCallback ev_cb;
        {
            std::lock_guard<std::mutex> lock(callback_mutex_);
            ev_cb = on_event_;
        }
        if (ev_cb) {
            try {
                ev_cb(
                    frame.header.msg_type,
                    frame.header.session_epoch,
                    std::span<const uint8_t>(frame.payload.data(), frame.payload.size()));
            } catch (...) {
            }
        }
        return;
    }

    if (!frame.header.is_response()) return;

    std::shared_ptr<Delivery> target;
    bool valid = false;
    bool more = false;
    {
        std::lock_guard lock(pending_mutex_);
        const auto pending = pending_.find(frame.header.request_id);
        if (pending == pending_.end()) return;

        const auto type = static_cast<IpcMsgType>(pending->second.type);
        const auto response_type = static_cast<IpcMsgType>(frame.header.msg_type);
        valid = response_type == type || (type == IpcMsgType::Ping && response_type == IpcMsgType::Pong);
        more = frame.header.has_more() && pending->second.streaming && !frame.header.is_error() && valid;
        if (frame.header.has_more() && !more) valid = false;
        target = pending->second.delivery;
        if (!more) pending_.erase(pending);
    }
    if (!valid) {
        cancel_remote(frame.header.request_id);
        deliver(target, core::make_result_info(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0,
            "unexpected_ipc_response"), {});
    } else if (frame.header.is_error()) {
        IpcErrorPayload error;
        const auto info = IpcProtocol::decode_error_payload(frame.payload, error)
            ? IpcProtocol::to_result_info(error)
            : core::make_result_info(RS_ERR_PROTOCOL, 0, RS_FAIL_REASON_NONE, 0, "malformed_error");
        deliver(target, info, {});
    } else {
        deliver(target, core::make_ok_result_info(), std::move(frame.payload), !more);
    }
}

void IpcClient::handle_channel_closed(rs_error_t reason) {
    connected_.store(false, std::memory_order_release);
    stop_timeout_.store(true, std::memory_order_release);
    timeout_cv_.notify_all();

    const bool was_local = local_close_.load(std::memory_order_acquire) ||
                           (reason == RS_ERR_CANCELLED);
    const rs_error_t drain_err = was_local ? RS_ERR_CANCELLED : RS_ERR_DISCONNECTED;
    const std::string_view drain_detail = was_local
        ? "client_closed"
        : (reason == RS_ERR_PROTOCOL ? "protocol_violation" : "peer_disconnected");

    drain_pending(drain_err, drain_detail);

    DisconnectCallback disc_cb;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        disc_cb = on_disconnect_;
    }
    if (disc_cb) {
        try {
            disc_cb(drain_err);
        } catch (...) {
        }
    }
}

void IpcClient::timeout_loop() {
    while (!stop_timeout_.load(std::memory_order_acquire)) {
        std::vector<std::pair<uint64_t, std::shared_ptr<Delivery>>> expired;
        {
            std::unique_lock<std::mutex> plock(pending_mutex_);
            if (pending_.empty()) {
                timeout_cv_.wait_for(plock, std::chrono::milliseconds(50), [this]() {
                    return stop_timeout_.load(std::memory_order_acquire) || !pending_.empty();
                });
                continue;
            }

            auto earliest = std::chrono::steady_clock::time_point::max();
            const auto now = std::chrono::steady_clock::now();
            for (auto it = pending_.begin(); it != pending_.end();) {
                if (now >= it->second.deadline) {
                    expired.emplace_back(it->first, std::move(it->second.delivery));
                    it = pending_.erase(it);
                } else {
                    if (it->second.deadline < earliest) {
                        earliest = it->second.deadline;
                    }
                    ++it;
                }
            }

            if (expired.empty() && !stop_timeout_.load(std::memory_order_acquire)) {
                const auto wait_dur = std::min<std::chrono::steady_clock::duration>(
                    earliest - now, std::chrono::milliseconds(50));
                if (wait_dur > std::chrono::steady_clock::duration::zero()) {
                    timeout_cv_.wait_for(plock, wait_dur);
                }
            }
        }

        if (!expired.empty()) {
            const rs_result_info_t info = core::make_result_info(
                RS_ERR_TIMEOUT, 0, RS_FAIL_REASON_NONE, 0, "request_timeout");
            for (const auto& [id, target] : expired) {
                cancel_remote(id);
                deliver(target, info, {});
            }
        }
    }
}

void IpcClient::drain_pending(rs_error_t error, std::string_view detail_code) {
    std::vector<std::shared_ptr<Delivery>> callbacks;
    {
        std::lock_guard<std::mutex> plock(pending_mutex_);
        if (pending_.empty()) {
            return;
        }
        callbacks.reserve(pending_.size());
        for (auto& [id, req] : pending_) {
            callbacks.push_back(std::move(req.delivery));
        }
        pending_.clear();
    }

    const rs_result_info_t info = core::make_result_info(
        error, 0, RS_FAIL_REASON_NONE, 0, detail_code);
    for (const auto& target : callbacks) deliver(target, info, {});
}

} // namespace readysteam::transport::ipc
