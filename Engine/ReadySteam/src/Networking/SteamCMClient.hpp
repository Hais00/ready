// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "Core/Logging.hpp"
#include "Networking/CMDirectory.hpp"
#include "Protocol/EMsg.hpp"
#include "Protocol/JobRegistry.hpp"
#include "Protocol/PacketFraming.hpp"

#include <ixwebsocket/IXWebSocket.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>

namespace readysteam::networking {

class SteamCMClient final {
public:
    struct Callbacks {
        std::function<void()> on_connected;
        std::function<void(bool user_initiated)> on_disconnected;
        std::function<void(const protocol::DecodedPacket&)> on_packet;
    };

    explicit SteamCMClient(
        const core::Logger* logger = nullptr,
        CMDirectory* directory = nullptr);
    ~SteamCMClient();

    SteamCMClient(const SteamCMClient&) = delete;
    SteamCMClient& operator=(const SteamCMClient&) = delete;

    void set_callbacks(Callbacks callbacks);

    bool connect(
        std::chrono::milliseconds timeout = std::chrono::seconds(10),
        std::string override_wss_url = {});
    void disconnect(bool user_initiated = true);

    bool is_connected() const noexcept {
        return connected_.load(std::memory_order_acquire);
    }

    uint64_t steam_id() const noexcept {
        return steam_id_.load(std::memory_order_acquire);
    }
    int32_t session_id() const noexcept {
        return session_id_.load(std::memory_order_acquire);
    }
    std::string current_endpoint() const;

    void set_heartbeat_interval(std::chrono::seconds interval);
    std::chrono::seconds heartbeat_interval() const;

    bool send_raw(std::span<const uint8_t> frame);

    bool send_proto(
        protocol::EMsg emsg,
        ::CMsgProtoBufHeader header,
        std::span<const uint8_t> body);

    bool send_extended(
        protocol::ExtendedClientMsgHdr header,
        std::span<const uint8_t> body);

    uint64_t send_service_method(
        std::string_view method_name,
        std::span<const uint8_t> request_bytes,
        bool authed,
        protocol::JobRegistry::Callback callback,
        std::chrono::milliseconds timeout = std::chrono::seconds(15));

    uint64_t send_proto_job(
        protocol::EMsg emsg,
        ::CMsgProtoBufHeader header,
        std::span<const uint8_t> body,
        protocol::JobRegistry::Callback callback,
        std::chrono::milliseconds timeout = std::chrono::seconds(15));

    bool cancel_job(uint64_t job_id);

    protocol::JobIdGenerator& job_id_generator() noexcept { return job_id_gen_; }
    protocol::JobRegistry& job_registry() noexcept { return job_registry_; }

private:
    void handle_ws_message(const ix::WebSocketMessagePtr& msg);
    void dispatch_decoded_packet(protocol::DecodedPacket&& pkt);
    void send_client_hello();
    void send_heartbeat_frame();
    void timer_loop();
    void stop_socket_bounded();

    const core::Logger* logger_{nullptr};
    std::unique_ptr<CMDirectory> owned_directory_;
    CMDirectory* directory_{nullptr};

    mutable std::mutex lifecycle_mutex_;
    mutable std::mutex ws_ptr_mutex_;
    mutable std::mutex cb_mutex_;
    Callbacks callbacks_;

    std::shared_ptr<ix::WebSocket> ws_;
    std::string current_endpoint_;
    std::atomic<std::thread::id> ws_thread_id_{};

    std::atomic<bool> connected_{false};
    std::atomic<bool> cancel_connect_{false};
    std::atomic<bool> user_initiated_close_{false};
    std::atomic<bool> disconnect_notified_{false};

    std::mutex close_mutex_;
    std::condition_variable close_cv_;
    bool close_ack_{false};

    std::mutex connect_mutex_;
    std::condition_variable connect_cv_;
    bool connect_finished_{false};
    bool connect_ok_{false};

    std::atomic<uint64_t> steam_id_{0};
    std::atomic<int32_t> session_id_{0};

    protocol::JobIdGenerator job_id_gen_;
    protocol::JobRegistry job_registry_;

    mutable std::mutex timer_mutex_;
    std::condition_variable timer_cv_;
    std::thread timer_thread_;
    bool timer_stop_{false};
    bool heartbeat_active_{false};
    std::chrono::seconds heartbeat_interval_{15};
    std::chrono::steady_clock::time_point last_heartbeat_sent_{};
};

} // namespace readysteam::networking
