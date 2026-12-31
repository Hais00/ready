// SPDX-License-Identifier: GPL-3.0-only
#include <doctest/doctest.h>

#include "Authentication/AuthSession.hpp"
#include "Authentication/GuardChallenge.hpp"
#include "Authentication/TokenLifecycle.hpp"
#include "Core/Crypto.hpp"
#include "Core/ErrorMapping.hpp"
#include "Core/Logging.hpp"

#include "../../Transport/IPC/IpcChannel.hpp"
#include "../../Transport/IPC/IpcClient.hpp"
#include "../../Transport/IPC/IpcCoreOperations.hpp"
#include "../../Transport/IPC/IpcProtocol.hpp"
#include "../../Transport/IPC/IpcServer.hpp"
#include "../../Transport/IPC/IpcSessionBridge.hpp"

#if defined(__APPLE__)
#  include "../../Platform/Darwin/DarwinUds.hpp"
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#  include <fcntl.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

namespace {

using namespace readysteam;
using namespace readysteam::transport::ipc;

std::string base64url_encode(std::string_view raw) {
    std::string b64 = core::base64_encode(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(raw.data()),
        raw.size()));
    std::string out;
    out.reserve(b64.size());
    for (char ch : b64) {
        if (ch == '+') {
            out.push_back('-');
        } else if (ch == '/') {
            out.push_back('_');
        } else if (ch == '=') {
            continue;
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

std::string make_synthetic_jwt(std::string_view header_json, std::string_view payload_json) {
    return base64url_encode(header_json) + "." +
           base64url_encode(payload_json) + "." +
           base64url_encode("synthetic-hmac-signature");
}

std::array<uint8_t, 16> make_uuid(uint8_t seed) {
    std::array<uint8_t, 16> u{};
    for (size_t i = 0; i < u.size(); ++i) {
        u[i] = static_cast<uint8_t>(seed + i);
    }
    return u;
}

std::array<uint8_t, kIpcSecretBytes> make_secret(uint8_t seed) {
    std::array<uint8_t, kIpcSecretBytes> s{};
    for (size_t i = 0; i < s.size(); ++i) {
        s[i] = static_cast<uint8_t>(seed ^ static_cast<uint8_t>(i * 13 + 7));
    }
    return s;
}

#if !defined(_WIN32)
bool make_test_socketpair(int fds[2]) noexcept {
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        const int flags = ::fcntl(fds[i], F_GETFD);
        if (flags >= 0) {
            ::fcntl(fds[i], F_SETFD, flags | FD_CLOEXEC);
        }
#if defined(SO_NOSIGPIPE)
        const int one = 1;
        ::setsockopt(fds[i], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    }
    return true;
}
#endif

} // namespace

TEST_CASE("IpcProtocol wire encoding roundtrip and header layout") {
    std::array<uint8_t, kIpcSecretBytes> secret{};
    REQUIRE(IpcProtocol::generate_session_secret(secret));

    IpcFrameHeader hdr;
    hdr.flags = kIpcFlagResponse;
    hdr.msg_type = 0x12345678u;
    hdr.request_id = 0x0102030405060708ULL;
    hdr.session_epoch = 42ULL;
    hdr.profile_uuid = make_uuid(0xA0);

    const std::vector<uint8_t> payload = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    std::vector<uint8_t> wire;
    REQUIRE(IpcProtocol::encode_frame(hdr, payload, secret, wire));
    REQUIRE(wire.size() == kIpcHeaderBytes + payload.size() + kIpcHmacBytes);

    // Check little-endian header fields directly on wire.
    CHECK(wire[0] == 'R');
    CHECK(wire[1] == 'D');
    CHECK(wire[2] == 'S');
    CHECK(wire[3] == 'M');
    CHECK(wire[4] == 1);
    CHECK(wire[5] == 0);
    CHECK(wire[6] == kIpcFlagResponse);
    CHECK(wire[7] == 0);
    CHECK(wire[12] == payload.size());
    CHECK(wire[13] == 0);

    IpcFrame decoded;
    CHECK(IpcProtocol::decode_frame(wire, secret, decoded) == IpcDecodeStatus::Valid);
    CHECK(decoded.header.protocol_version == kIpcProtocolVersion);
    CHECK(decoded.header.flags == kIpcFlagResponse);
    CHECK(decoded.header.msg_type == hdr.msg_type);
    CHECK(decoded.header.payload_length == payload.size());
    CHECK(decoded.header.request_id == hdr.request_id);
    CHECK(decoded.header.session_epoch == hdr.session_epoch);
    CHECK(decoded.header.profile_uuid == hdr.profile_uuid);
    CHECK(decoded.payload == payload);
}

TEST_CASE("IpcProtocol rejects bad magic, version, oversize, truncation, and HMAC tampering") {
    const auto secret = make_secret(0x55);
    const auto wrong_secret = make_secret(0x56);

    IpcFrameHeader hdr;
    hdr.msg_type = static_cast<uint32_t>(IpcMsgType::UserBase);
    hdr.request_id = 77;
    hdr.session_epoch = 1;
    hdr.profile_uuid = make_uuid(0x11);

    const std::vector<uint8_t> payload = {'h', 'e', 'l', 'l', 'o'};
    std::vector<uint8_t> wire;
    REQUIRE(IpcProtocol::encode_frame(hdr, payload, secret, wire));

    IpcFrame out;

    // Bad magic
    {
        auto bad = wire;
        bad[0] = 'X';
        CHECK(IpcProtocol::decode_frame(bad, secret, out) == IpcDecodeStatus::BadMagic);
    }

    // Bad version
    {
        auto bad = wire;
        bad[4] = 2;
        CHECK(IpcProtocol::decode_frame(bad, secret, out) == IpcDecodeStatus::BadVersion);
    }

    // Oversize payload (> 4 MiB)
    {
        auto bad = wire;
        const uint32_t oversize = kIpcMaxPayloadBytes + 1u;
        bad[12] = static_cast<uint8_t>(oversize & 0xFFu);
        bad[13] = static_cast<uint8_t>((oversize >> 8) & 0xFFu);
        bad[14] = static_cast<uint8_t>((oversize >> 16) & 0xFFu);
        bad[15] = static_cast<uint8_t>((oversize >> 24) & 0xFFu);
        CHECK(IpcProtocol::decode_frame(bad, secret, out) == IpcDecodeStatus::OversizePayload);
    }

    // Truncated
    {
        auto trunc = std::span<const uint8_t>(wire.data(), wire.size() - 1);
        CHECK(IpcProtocol::decode_frame(trunc, secret, out) == IpcDecodeStatus::Truncated);
    }

    // Tampered payload
    {
        auto bad = wire;
        bad[kIpcHeaderBytes] ^= 0x01u;
        CHECK(IpcProtocol::decode_frame(bad, secret, out) == IpcDecodeStatus::BadHmac);
    }

    // Tampered header (flags)
    {
        auto bad = wire;
        bad[6] ^= 0x01u;
        CHECK(IpcProtocol::decode_frame(bad, secret, out) == IpcDecodeStatus::BadHmac);
    }

    // Tampered HMAC trailer
    {
        auto bad = wire;
        bad.back() ^= 0x80u;
        CHECK(IpcProtocol::decode_frame(bad, secret, out) == IpcDecodeStatus::BadHmac);
    }

    // Wrong secret
    CHECK(IpcProtocol::decode_frame(wire, wrong_secret, out) == IpcDecodeStatus::BadHmac);
}

#if !defined(_WIN32)
TEST_CASE("IpcChannel closes immediately without echoing untrusted bytes on bad frames") {
    auto run_bad_wire_test = [](const std::vector<uint8_t>& bad_bytes) {
        int fds[2]{-1, -1};
        REQUIRE(make_test_socketpair(fds));

        IpcChannelConfig cfg;
        cfg.session_secret = make_secret(0x42);
        cfg.expected_profile_uuid = make_uuid(0x01);
        cfg.enforce_profile_uuid = true;

        auto transport = std::make_shared<PosixFdTransport>(fds[0], true);
        IpcChannel channel(transport, cfg);

        std::mutex mtx;
        std::condition_variable cv;
        bool closed = false;
        rs_error_t close_reason = RS_OK;
        std::atomic<int> frames_seen{0};

        REQUIRE(channel.start(
            [&](IpcFrame&&) { frames_seen.fetch_add(1); },
            [&](rs_error_t reason) {
                std::lock_guard<std::mutex> lock(mtx);
                close_reason = reason;
                closed = true;
                cv.notify_all();
            }));

        const ssize_t written = ::write(fds[1], bad_bytes.data(), bad_bytes.size());
        REQUIRE(written == static_cast<ssize_t>(bad_bytes.size()));

        {
            std::unique_lock<std::mutex> lock(mtx);
            REQUIRE(cv.wait_for(lock, std::chrono::seconds(2), [&]() { return closed; }));
        }

        CHECK(close_reason == RS_ERR_PROTOCOL);
        CHECK(frames_seen.load() == 0);
        CHECK(channel.protocol_error_count() == 1);

        // Verify zero bytes were echoed back to the untrusted sender before EOF.
        std::array<uint8_t, 64> rx{};
        struct pollfd pfd{};
        pfd.fd = fds[1];
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, 500);
        CHECK(pr >= 0);
        if (pr > 0) {
            const ssize_t n = ::read(fds[1], rx.data(), rx.size());
            CHECK(n == 0);
        }

        ::close(fds[1]);
    };

    SUBCASE("Bad magic") {
        std::vector<uint8_t> junk(64, 'Z');
        run_bad_wire_test(junk);
    }

    SUBCASE("Bad HMAC on valid header") {
        IpcFrameHeader hdr;
        hdr.msg_type = static_cast<uint32_t>(IpcMsgType::Ping);
        hdr.request_id = 1;
        hdr.session_epoch = 1;
        hdr.profile_uuid = make_uuid(0x01);
        std::vector<uint8_t> wire;
        REQUIRE(IpcProtocol::encode_frame(hdr, {}, make_secret(0x42), wire));
        wire.back() ^= 0xFFu;
        run_bad_wire_test(wire);
    }

    SUBCASE("Oversize header without sending payload") {
        std::array<uint8_t, kIpcHeaderBytes> raw_hdr{};
        IpcFrameHeader hdr;
        hdr.msg_type = static_cast<uint32_t>(IpcMsgType::UserBase);
        hdr.request_id = 1;
        hdr.session_epoch = 1;
        hdr.profile_uuid = make_uuid(0x01);
        REQUIRE(IpcProtocol::encode_header(hdr, raw_hdr));
        const uint32_t oversize = kIpcMaxPayloadBytes + 128u;
        raw_hdr[12] = static_cast<uint8_t>(oversize & 0xFFu);
        raw_hdr[13] = static_cast<uint8_t>((oversize >> 8) & 0xFFu);
        raw_hdr[14] = static_cast<uint8_t>((oversize >> 16) & 0xFFu);
        raw_hdr[15] = static_cast<uint8_t>((oversize >> 24) & 0xFFu);
        run_bad_wire_test(std::vector<uint8_t>(raw_hdr.begin(), raw_hdr.end()));
    }
}

TEST_CASE("IpcServer and IpcClient end-to-end over socketpair: RPC, events, cancel, timeout, fencing, crash recovery") {
    const auto secret = make_secret(0x7A);
    const auto profile_a = make_uuid(0x10);
    const auto profile_b = make_uuid(0x20);

    int fds[2]{-1, -1};
    REQUIRE(make_test_socketpair(fds));

    IpcServerConfig srv_cfg;
    srv_cfg.session_secret = secret;
    srv_cfg.profile_uuid = profile_a;
    srv_cfg.initial_session_epoch = 5;
    IpcServer server(srv_cfg);

    std::atomic<int> handler_calls{0};
    std::atomic<bool> cancel_observed{false};
    std::mutex cancel_mtx;
    std::condition_variable cancel_cv;
    std::mutex worker_mtx;
    std::vector<std::thread> worker_threads;

    server.set_request_handler([&](std::shared_ptr<IpcRequestContext> ctx) {
        handler_calls.fetch_add(1);
        const uint32_t m = ctx->msg_type();
        if (m == static_cast<uint32_t>(IpcMsgType::UserBase) + 1) {
            // Echo + 1 byte marker
            std::vector<uint8_t> out = ctx->payload();
            out.push_back(0xEE);
            ctx->reply(out);
        } else if (m == static_cast<uint32_t>(IpcMsgType::UserBase) + 2) {
            // Long operation waiting for MSG_CANCEL
            ctx->set_cancel_handler([&]() {
                {
                    std::lock_guard<std::mutex> lock(cancel_mtx);
                    cancel_observed.store(true);
                }
                cancel_cv.notify_all();
            });
        } else if (m == static_cast<uint32_t>(IpcMsgType::UserBase) + 3) {
            // Intentionally never reply -> triggers client timeout
        } else if (m == static_cast<uint32_t>(IpcMsgType::UserBase) + 4) {
            // Concurrent delayed reply on worker thread
            std::lock_guard<std::mutex> lock(worker_mtx);
            worker_threads.emplace_back([ctx]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                ctx->reply(ctx->payload());
            });
        } else {
            ctx->reply_error(RS_ERR_NOT_IMPLEMENTED, 0, RS_FAIL_REASON_NONE, 0, "unknown_msg");
        }
    });

    REQUIRE(server.attach_transport(std::make_shared<PosixFdTransport>(fds[0], true)));

    IpcClientConfig cli_cfg;
    cli_cfg.session_secret = secret;
    cli_cfg.profile_uuid = profile_a;
    cli_cfg.session_epoch = 5;
    cli_cfg.default_timeout = std::chrono::seconds(2);
    IpcClient client(cli_cfg);

    std::mutex ev_mtx;
    std::condition_variable ev_cv;
    std::vector<std::vector<uint8_t>> events_rx;
    client.set_event_callback([&](uint32_t msg_type, uint64_t epoch, std::span<const uint8_t> payload) {
        CHECK(msg_type == static_cast<uint32_t>(IpcMsgType::Event));
        CHECK(epoch == 5);
        std::lock_guard<std::mutex> lock(ev_mtx);
        events_rx.emplace_back(payload.begin(), payload.end());
        ev_cv.notify_all();
    });

    REQUIRE(client.attach_transport(std::make_shared<PosixFdTransport>(fds[1], true)));

    SUBCASE("Request/Response and Unsolicited Event") {
        std::promise<std::pair<rs_result_info_t, std::vector<uint8_t>>> prom;
        auto fut = prom.get_future();
        const std::vector<uint8_t> req_data = {10, 20, 30};
        const uint64_t rid = client.send_request(
            static_cast<uint32_t>(IpcMsgType::UserBase) + 1,
            req_data,
            [&](const rs_result_info_t& st, std::vector<uint8_t>&& payload) {
                prom.set_value({st, std::move(payload)});
            });
        REQUIRE(rid != 0);
        REQUIRE(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        auto [st, resp] = fut.get();
        CHECK(st.error == RS_OK);
        CHECK(resp == std::vector<uint8_t>{10, 20, 30, 0xEE});

        const std::vector<uint8_t> ev_payload = {'e', 'v', '1'};
        CHECK(server.send_event(static_cast<uint32_t>(IpcMsgType::Event), ev_payload) == 1);
        std::unique_lock<std::mutex> lock(ev_mtx);
        REQUIRE(ev_cv.wait_for(lock, std::chrono::seconds(2), [&]() { return !events_rx.empty(); }));
        CHECK(events_rx[0] == ev_payload);
    }

    SUBCASE("MSG_CANCEL cancels active server request") {
        std::promise<rs_result_info_t> prom;
        auto fut = prom.get_future();
        const uint64_t rid = client.send_request(
            static_cast<uint32_t>(IpcMsgType::UserBase) + 2,
            {},
            [&](const rs_result_info_t& st, std::vector<uint8_t>&&) {
                prom.set_value(st);
            });
        REQUIRE(rid != 0);

        // Give server a moment to register active request
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        CHECK(client.cancel_request(rid) == RS_OK);

        REQUIRE(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        CHECK(fut.get().error == RS_ERR_CANCELLED);

        std::unique_lock<std::mutex> lock(cancel_mtx);
        REQUIRE(cancel_cv.wait_for(lock, std::chrono::seconds(2), [&]() {
            return cancel_observed.load();
        }));
    }

    SUBCASE("Monotonic request timeout") {
        std::promise<rs_result_info_t> prom;
        auto fut = prom.get_future();
        const uint64_t rid = client.send_request(
            static_cast<uint32_t>(IpcMsgType::UserBase) + 3,
            {},
            [&](const rs_result_info_t& st, std::vector<uint8_t>&&) {
                prom.set_value(st);
            },
            std::chrono::milliseconds(100));
        REQUIRE(rid != 0);
        REQUIRE(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        CHECK(fut.get().error == RS_ERR_TIMEOUT);
    }

    SUBCASE("Concurrent requests") {
        constexpr int kThreads = 4;
        constexpr int kPerThread = 10;
        std::vector<std::thread> threads;
        std::atomic<int> ok_count{0};

        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t]() {
                for (int i = 0; i < kPerThread; ++i) {
                    std::promise<std::pair<rs_error_t, std::vector<uint8_t>>> prom;
                    auto fut = prom.get_future();
                    const std::vector<uint8_t> body = {
                        static_cast<uint8_t>(t),
                        static_cast<uint8_t>(i)
                    };
                    const uint64_t rid = client.send_request(
                        static_cast<uint32_t>(IpcMsgType::UserBase) + 4,
                        body,
                        [&](const rs_result_info_t& st, std::vector<uint8_t>&& payload) {
                            prom.set_value({st.error, std::move(payload)});
                        });
                    if (rid != 0 && fut.wait_for(std::chrono::seconds(3)) == std::future_status::ready) {
                        auto [err, resp] = fut.get();
                        if (err == RS_OK && resp == body) {
                            ok_count.fetch_add(1);
                        }
                    }
                }
            });
        }
        for (auto& th : threads) {
            th.join();
        }
        CHECK(ok_count.load() == kThreads * kPerThread);
    }

    SUBCASE("Server crash recovery drains pending requests with RS_ERR_DISCONNECTED") {
        std::vector<std::future<rs_error_t>> futs;
        std::vector<std::promise<rs_error_t>> proms(4);
        for (size_t i = 0; i < proms.size(); ++i) {
            futs.push_back(proms[i].get_future());
            const uint64_t rid = client.send_request(
                static_cast<uint32_t>(IpcMsgType::UserBase) + 3,
                {},
                [p = &proms[i]](const rs_result_info_t& st, std::vector<uint8_t>&&) {
                    p->set_value(st.error);
                },
                std::chrono::seconds(10));
            REQUIRE(rid != 0);
        }

        // Simulate abrupt server stop / crash
        server.stop();

        for (auto& f : futs) {
            REQUIRE(f.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
            CHECK(f.get() == RS_ERR_DISCONNECTED);
        }
        CHECK_FALSE(client.is_connected());
    }

    SUBCASE("Profile UUID isolation and stale session_epoch fencing") {
        // Attach a second client with profile_b (mismatched UUID) and stale epoch
        int fds2[2]{-1, -1};
        REQUIRE(make_test_socketpair(fds2));
        REQUIRE(server.attach_transport(std::make_shared<PosixFdTransport>(fds2[0], true)));

        // Direct channel sending mismatched profile_uuid to server
        IpcChannelConfig raw_cfg;
        raw_cfg.session_secret = secret;
        raw_cfg.enforce_profile_uuid = false;
        IpcChannel raw_peer(std::make_shared<PosixFdTransport>(fds2[1], true), raw_cfg);

        std::mutex rx_mtx;
        std::condition_variable rx_cv;
        std::vector<IpcFrame> replies;
        REQUIRE(raw_peer.start(
            [&](IpcFrame&& f) {
                std::lock_guard<std::mutex> lock(rx_mtx);
                replies.push_back(std::move(f));
                rx_cv.notify_all();
            },
            [](rs_error_t) {}));

        const int before_calls = handler_calls.load();

        // 1. Mismatched profile_uuid
        IpcFrameHeader bad_uuid_hdr;
        bad_uuid_hdr.msg_type = static_cast<uint32_t>(IpcMsgType::UserBase) + 1;
        bad_uuid_hdr.request_id = 101;
        bad_uuid_hdr.session_epoch = 5;
        bad_uuid_hdr.profile_uuid = profile_b;
        REQUIRE(raw_peer.send_frame(bad_uuid_hdr, {}));

        {
            std::unique_lock<std::mutex> lock(rx_mtx);
            REQUIRE(rx_cv.wait_for(lock, std::chrono::seconds(2), [&]() { return replies.size() >= 1; }));
        }
        IpcErrorPayload err1;
        REQUIRE(IpcProtocol::decode_error_payload(replies[0].payload, err1));
        CHECK(err1.error == RS_ERR_PROFILE_ISOLATION);
        CHECK(server.rejected_uuid_count() == 1);

        // 2. Stale session_epoch
        IpcFrameHeader stale_epoch_hdr;
        stale_epoch_hdr.msg_type = static_cast<uint32_t>(IpcMsgType::UserBase) + 1;
        stale_epoch_hdr.request_id = 102;
        stale_epoch_hdr.session_epoch = 2; // < server epoch 5
        stale_epoch_hdr.profile_uuid = profile_a;
        REQUIRE(raw_peer.send_frame(stale_epoch_hdr, {}));

        {
            std::unique_lock<std::mutex> lock(rx_mtx);
            REQUIRE(rx_cv.wait_for(lock, std::chrono::seconds(2), [&]() { return replies.size() >= 2; }));
        }
        IpcErrorPayload err2;
        REQUIRE(IpcProtocol::decode_error_payload(replies[1].payload, err2));
        CHECK(err2.error == RS_ERR_PROTOCOL);
        CHECK(std::string(err2.detail_code) == "stale_session_epoch");
        CHECK(server.rejected_epoch_count() == 1);
        CHECK(handler_calls.load() == before_calls);

        raw_peer.close();
    }

    client.close();
    server.stop();
    {
        std::lock_guard<std::mutex> lock(worker_mtx);
        for (auto& wt : worker_threads) {
            if (wt.joinable()) {
                wt.join();
            }
        }
        worker_threads.clear();
    }
}
#endif

#if defined(__APPLE__)
TEST_CASE("DarwinUds real AF_UNIX server/client, getpeereid, and SCM_RIGHTS FD passing") {
    const auto sock_path = (std::filesystem::temp_directory_path() /
        ("rs_ipc_test_" + std::to_string(::getpid()) + ".sock")).string();
    ::unlink(sock_path.c_str());

    const auto secret = make_secret(0x99);
    const auto profile = make_uuid(0x33);

    IpcServerConfig srv_cfg;
    srv_cfg.session_secret = secret;
    srv_cfg.profile_uuid = profile;
    srv_cfg.initial_session_epoch = 1;
    IpcServer server(srv_cfg);

    server.set_request_handler([](std::shared_ptr<IpcRequestContext> ctx) {
        std::vector<uint8_t> out = {'O', 'K', ':'};
        out.insert(out.end(), ctx->payload().begin(), ctx->payload().end());
        ctx->reply(out);
    });

    REQUIRE(server.start_listen(sock_path));

    IpcClientConfig cli_cfg;
    cli_cfg.session_secret = secret;
    cli_cfg.profile_uuid = profile;
    cli_cfg.session_epoch = 1;
    IpcClient client(cli_cfg);

    REQUIRE(client.connect_endpoint(sock_path));

    std::promise<std::pair<rs_error_t, std::vector<uint8_t>>> prom;
    auto fut = prom.get_future();
    const std::vector<uint8_t> msg = {'u', 'd', 's'};
    const uint64_t rid = client.send_request(
        static_cast<uint32_t>(IpcMsgType::UserBase) + 10,
        msg,
        [&](const rs_result_info_t& st, std::vector<uint8_t>&& payload) {
            prom.set_value({st.error, std::move(payload)});
        });
    REQUIRE(rid != 0);
    REQUIRE(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    auto [err, resp] = fut.get();
    CHECK(err == RS_OK);
    CHECK(resp == std::vector<uint8_t>{'O', 'K', ':', 'u', 'd', 's'});

    client.close();
    server.stop();
    ::unlink(sock_path.c_str());

    // Verify DarwinUds socketpair + getpeereid + SCM_RIGHTS FD passing
    int sp[2]{-1, -1};
    REQUIRE(platform::darwin::DarwinUds::create_socketpair(sp));
    CHECK(platform::darwin::DarwinUds::verify_peer_same_uid(sp[0]));
    CHECK(platform::darwin::DarwinUds::verify_peer_same_uid(sp[1]));

    int pipe_fds[2]{-1, -1};
    REQUIRE(::pipe(pipe_fds) == 0);
    REQUIRE(platform::darwin::DarwinUds::send_fd(sp[0], pipe_fds[0], 0x4A));
    ::close(pipe_fds[0]);

    int received_fd = -1;
    uint8_t tag = 0;
    REQUIRE(platform::darwin::DarwinUds::recv_fd(sp[1], received_fd, &tag));
    CHECK(tag == 0x4A);
    CHECK(received_fd >= 0);
    CHECK((::fcntl(received_fd, F_GETFD) & FD_CLOEXEC) != 0);

    const char sample[] = "fdpass";
    REQUIRE(::write(pipe_fds[1], sample, sizeof(sample)) == static_cast<ssize_t>(sizeof(sample)));
    char read_buf[16]{};
    REQUIRE(::read(received_fd, read_buf, sizeof(sample)) == static_cast<ssize_t>(sizeof(sample)));
    CHECK(std::string(read_buf) == "fdpass");

    ::close(received_fd);
    ::close(pipe_fds[1]);
    platform::darwin::DarwinUds::close_fd(sp[0]);
    platform::darwin::DarwinUds::close_fd(sp[1]);
}
#endif

TEST_CASE("TokenLifecycle JWT claim inspection, refresh window, SecretBuffer, and revocation") {
    struct LogCapture {
        std::vector<std::string> lines;
        static void cb(rs_log_level_t, const char*, const char* msg, void* ud) {
            static_cast<LogCapture*>(ud)->lines.emplace_back(msg);
        }
    } capture;

    core::Logger logger;
    logger.configure(RS_LOG_DEBUG, &LogCapture::cb, &capture);

    const std::string jwt = make_synthetic_jwt(
        R"({"alg":"EdDSA","typ":"JWT"})",
        R"({"iss":"steam","sub":"76561198000000001","per":1,"iat":1700000000,"exp":1700003600,"jti":"abc123"})");

    auth::JwtClaims claims;
    REQUIRE(auth::TokenLifecycle::inspect_jwt(jwt, claims, &logger));
    CHECK(claims.valid);
    CHECK(claims.sub == "76561198000000001");
    CHECK(claims.steam_id == 76561198000000001ULL);
    CHECK(claims.iss == "steam");
    CHECK(claims.has_per);
    CHECK(claims.per == 1);
    CHECK(claims.has_exp);
    CHECK(claims.exp == 1700003600);
    CHECK(claims.has_iat);
    CHECK(claims.iat == 1700000000);
    CHECK(claims.jti == "abc123");

    // Ensure raw token never leaked into logs
    for (const auto& line : capture.lines) {
        CHECK(line.find(jwt) == std::string::npos);
        CHECK(line.find("synthetic-hmac-signature") == std::string::npos);
    }

    CHECK_FALSE(auth::TokenLifecycle::is_expired(claims, 1700001000, 30));
    CHECK_FALSE(auth::TokenLifecycle::needs_refresh(claims, 1700001000, 300));
    CHECK(auth::TokenLifecycle::needs_refresh(claims, 1700003400, 300));
    CHECK(auth::TokenLifecycle::is_expired(claims, 1700003580, 30));
    CHECK(auth::TokenLifecycle::seconds_remaining(claims, 1700003500) == 100);
    CHECK(auth::TokenLifecycle::seconds_remaining(claims, 1700004000) == 0);

    // Invalid JWTs
    auth::JwtClaims bad;
    CHECK_FALSE(auth::TokenLifecycle::inspect_jwt("not-a-jwt", bad));
    CHECK_FALSE(auth::TokenLifecycle::inspect_jwt("a.b", bad));
    CHECK_FALSE(auth::TokenLifecycle::inspect_jwt("a.b.c.d", bad));
    CHECK_FALSE(auth::TokenLifecycle::inspect_jwt("!!!.@@@.###", bad));

    // ManagedTokenState & SecretBuffer storage
    auth::ManagedTokenState state;
    state.set_account_name("test_user");
    REQUIRE(state.set_refresh_token(jwt, &logger));
    CHECK(state.has_refresh_token());
    CHECK(state.refresh_token().as_string_view() == jwt);
    CHECK_FALSE(state.refresh_token_expired(1700001000));
    CHECK(state.refresh_token_expired(1700003600));

    state.mark_revoked();
    CHECK(state.is_revoked());
    CHECK_FALSE(state.has_refresh_token());
    CHECK(state.refresh_token().empty());

    // Revocation / invalid-grant detection
    CHECK(auth::TokenLifecycle::is_revoked_or_invalid_grant(core::EResult::Revoked));
    CHECK(auth::TokenLifecycle::is_revoked_or_invalid_grant(core::EResult::Expired));
    CHECK(auth::TokenLifecycle::is_revoked_or_invalid_grant(core::EResult::CachedCredentialInvalid));
    CHECK(auth::TokenLifecycle::is_revoked_or_invalid_grant(core::EResult::Fail, "invalid_grant"));
    CHECK_FALSE(auth::TokenLifecycle::is_revoked_or_invalid_grant(core::EResult::NoConnection));
}

TEST_CASE("Steam Guard switches only to offered methods and retires the previous prompt") {
    auth::GuardChallengeStateMachine guard(2);
    const auto push = RS_GUARD_DEVICE_CONFIRMATION;
    const auto device = RS_GUARD_DEVICE_CODE;
    const auto email = RS_GUARD_EMAIL_CODE;
    const uint8_t offered = guard.bit(push) | guard.bit(device);
    CHECK(guard.bit(UINT32_MAX) == 0);
    CHECK(guard.begin(email, "bad", {}, false, offered) == RS_ERR_INVALID_ARG);
    CHECK(guard.begin(push, "bad", {}, false, 0xff) == RS_ERR_INVALID_ARG);
    REQUIRE(guard.begin(push, "push", {}, false, offered) == RS_OK);
    CHECK(guard.offered() == 5);
    CHECK(guard.select_method("push", email, "bad") == RS_ERR_INVALID_ARG);
    CHECK(guard.select_method("push", UINT32_MAX, "bad") == RS_ERR_INVALID_ARG);
    CHECK(guard.select_method("push", device, "push") == RS_ERR_INVALID_ARG);
    CHECK(guard.select_method("old", device, "bad") == RS_ERR_AUTH_REQUIRED);
    REQUIRE(guard.select_method("push", device, "code") == RS_OK);
    CHECK(guard.confirm_device_approval() == RS_ERR_INVALID_ARG);
    CHECK(guard.select_method("push", push, "bad") == RS_ERR_AUTH_REQUIRED);
    std::string normalized;
    CHECK(guard.submit_code("push", "ABCDE", normalized) == RS_ERR_INVALID_ARG);
    REQUIRE(guard.submit_code("code", "ABCDE", normalized) == RS_OK);
    CHECK(guard.select_method("code", push, "bad") == RS_ERR_BUSY);
    REQUIRE(guard.retry_after_rejection("retry") == RS_OK);
    CHECK(guard.previous_incorrect());
    CHECK(guard.submit_code("code", "ABCDE", normalized) == RS_ERR_INVALID_ARG);
    REQUIRE(guard.select_method("retry", push, "push2") == RS_OK);
    REQUIRE(guard.select_method("push2", device, "code2") == RS_OK);
    CHECK(guard.attempts_remaining() == 1);
    REQUIRE(guard.submit_code("code2", "ABCDE", normalized) == RS_OK);
    CHECK(guard.retry_after_rejection("retry2") == RS_ERR_RATE_LIMITED);
    CHECK(guard.select_method("code2", push, "bad") == RS_ERR_RATE_LIMITED);
}

TEST_CASE("Steam Guard email, expiry and cancellation remain scoped to one login") {
    auth::GuardChallengeStateMachine guard;
    REQUIRE(guard.begin(RS_GUARD_DEVICE_CODE, "device", {}, false, 7) == RS_OK);
    REQUIRE(guard.select_method("device", RS_GUARD_EMAIL_CODE, "email") == RS_OK);
    CHECK(guard.method() == RS_GUARD_EMAIL_CODE);
    CHECK(guard.offered() == 7);
    REQUIRE(guard.select_method("email", RS_GUARD_DEVICE_CONFIRMATION, "confirm") == RS_OK);
    guard.expire();
    CHECK(guard.select_method("confirm", RS_GUARD_EMAIL_CODE, "bad") == RS_ERR_TIMEOUT);
    REQUIRE(guard.begin(RS_GUARD_EMAIL_CODE, "other", {}, false, 3) == RS_OK);
    guard.cancel();
    CHECK(guard.select_method("other", RS_GUARD_DEVICE_CODE, "bad") == RS_ERR_CANCELLED);
    guard.reset();
    CHECK(guard.offered() == 0);
    CHECK(guard.select_method("other", RS_GUARD_DEVICE_CODE, "bad") == RS_ERR_AUTH_REQUIRED);
}

TEST_CASE("QR remote interaction reports once per poll session and retains the challenge") {
    auth::PollSessionParams poll;
    poll.initial_challenge_url = "https://fixture.invalid/qr";
    int count = 0;
    poll.on_remote_interaction = [&] { ++count; };
    CAuthentication_PollAuthSessionStatus_Response response;
    poll.observe_interaction(response.had_remote_interaction());
    CHECK(count == 0);
    response.set_had_remote_interaction(true);
    poll.observe_interaction(response.had_remote_interaction());
    poll.observe_interaction(response.had_remote_interaction());
    CHECK(count == 1);
    CHECK(poll.initial_challenge_url == "https://fixture.invalid/qr");
}

TEST_CASE("GuardChallengeStateMachine validates DeviceCode, EmailCode, DeviceConfirmation, and retry limits") {
    auth::GuardChallengeStateMachine sm(3);
    CHECK(sm.state() == auth::GuardChallengeState::Idle);

    // DeviceCode flow
    REQUIRE(sm.begin(RS_GUARD_DEVICE_CODE, "chal-1", "Enter TOTP") == RS_OK);
    CHECK(sm.state() == auth::GuardChallengeState::AwaitingCode);
    CHECK(sm.attempts_remaining() == 3);

    std::string norm;
    CHECK(sm.submit_code("chal-1", "!!", norm) == RS_ERR_INVALID_GUARD_CODE);
    CHECK(sm.attempts_remaining() == 2);

    CHECK(sm.submit_code("chal-1", " ab12c ", norm) == RS_OK);
    CHECK(norm == "AB12C");
    CHECK(sm.state() == auth::GuardChallengeState::Submitted);

    // Wrong code returned by server -> back to AwaitingCode
    CHECK(sm.record_verification_result(false, true) == RS_ERR_INVALID_GUARD_CODE);
    CHECK(sm.state() == auth::GuardChallengeState::AwaitingCode);
    CHECK(sm.previous_incorrect());
    CHECK(sm.attempts_remaining() == 1);

    // 3rd attempt wrong -> Exhausted
    CHECK(sm.submit_code("chal-1", "XYZ89", norm) == RS_OK);
    CHECK(sm.record_verification_result(false, true) == RS_ERR_RATE_LIMITED);
    CHECK(sm.state() == auth::GuardChallengeState::Exhausted);
    CHECK(sm.submit_code("chal-1", "XYZ89", norm) == RS_ERR_RATE_LIMITED);

    // EmailCode success
    REQUIRE(sm.begin(RS_GUARD_EMAIL_CODE, "chal-email", "Check email") == RS_OK);
    CHECK(sm.submit_code("chal-email", "qwert", norm) == RS_OK);
    CHECK(norm == "QWERT");
    CHECK(sm.record_verification_result(true, false) == RS_OK);
    CHECK(sm.state() == auth::GuardChallengeState::Accepted);

    // DeviceConfirmation flow
    REQUIRE(sm.begin(RS_GUARD_DEVICE_CONFIRMATION, "chal-conf", "Approve in Steam Mobile") == RS_OK);
    CHECK(sm.state() == auth::GuardChallengeState::AwaitingConfirmation);
    CHECK(sm.submit_code("chal-conf", "AB12C", norm) == RS_ERR_INVALID_ARG);
    CHECK(sm.confirm_device_approval() == RS_OK);
    CHECK(sm.state() == auth::GuardChallengeState::Accepted);

    // Cancel flow
    REQUIRE(sm.begin(RS_GUARD_DEVICE_CODE, "chal-2") == RS_OK);
    sm.cancel();
    CHECK(sm.state() == auth::GuardChallengeState::Cancelled);
    CHECK(sm.submit_code("chal-2", "AB12C", norm) == RS_ERR_CANCELLED);
}

#if !defined(_WIN32) && RS_HAS_SESSION_INTERNALS
TEST_CASE("RS_TRANSPORT_IPC C ABI connects over RDSM UDS to IpcSessionDispatcher, forwards events, and tears down cleanly") {
    using namespace readysteam::session;

    const auto profile_uuid = make_uuid(0x31);
    const auto gen_uuid = make_uuid(0x41);
    const auto secret = make_secret(0x7C);
    const auto wrong_secret = make_secret(0x7D);

    const std::string sock_path = "/tmp/rs-ipc-bridge-test-" + std::to_string(static_cast<unsigned long>(::getpid())) + ".sock";
    ::unlink(sock_path.c_str());

    IpcServerConfig srv_cfg;
    srv_cfg.session_secret = secret;
    srv_cfg.profile_uuid = profile_uuid;
    srv_cfg.initial_session_epoch = 1;
    srv_cfg.enforce_profile_uuid = true;
    srv_cfg.require_same_uid = true;

    IpcServer server(srv_cfg);
    auto mgr = std::make_shared<SessionManager>(RuntimeConfig{});
    ProfileSessionConfig srv_sess_cfg;
    srv_sess_cfg.profile_uuid = profile_uuid;
    srv_sess_cfg.generation_uuid = gen_uuid;

    rs_error_t disp_err = RS_OK;
    auto dispatcher = IpcSessionDispatcher::create(mgr, srv_sess_cfg, &server, &disp_err);
    REQUIRE(disp_err == RS_OK);
    REQUIRE(dispatcher != nullptr);
    REQUIRE(server.start_listen(sock_path));

    // Create RS_TRANSPORT_IPC runtime via C ABI
    rs_runtime_config_t rt_cfg{};
    rt_cfg.header = RS_STRUCT_HEADER_INIT(rs_runtime_config_t);
    rt_cfg.transport_mode = RS_TRANSPORT_IPC;
    rt_cfg.log_level = RS_LOG_WARN;
    rs_runtime_t rt = nullptr;
    REQUIRE(rs_runtime_create(&rt_cfg, &rt) == RS_OK);

    rs_session_config_t sess_cfg{};
    sess_cfg.header = RS_STRUCT_HEADER_INIT(rs_session_config_t);
    std::memcpy(sess_cfg.profile_uuid, profile_uuid.data(), 16);
    std::memcpy(sess_cfg.generation_uuid, gen_uuid.data(), 16);
    sess_cfg.ipc_socket_path = sock_path.c_str();
    sess_cfg.request_timeout_sec = 5;

    // Wrong HMAC secret must fail handshake
    rs_session_t bad_sess = nullptr;
    CHECK(rs_session_create_ipc(rt, &sess_cfg, wrong_secret.data(), 32, nullptr, nullptr, &bad_sess) != RS_OK);
    CHECK(bad_sess == nullptr);

    struct EventLog {
        std::mutex mtx;
        std::condition_variable cv;
        std::vector<rs_connection_state_t> states;
        std::vector<std::string> reasons;
    } ev_log;

    auto on_ev = [](const rs_event_t* ev, void* ud) {
        if (!ev || ev->kind != RS_EVENT_STATE) return;
        auto* log = static_cast<EventLog*>(ud);
        std::lock_guard<std::mutex> lock(log->mtx);
        log->states.push_back(ev->data.state.state);
        log->reasons.emplace_back(ev->data.state.reason);
        log->cv.notify_all();
    };

    rs_session_t sess = nullptr;
    REQUIRE(rs_session_create_ipc(rt, &sess_cfg, secret.data(), 32, on_ev, &ev_log, &sess) == RS_OK);
    REQUIRE(sess != nullptr);

    // Snapshot over IPC
    rs_session_snapshot_t* snap = nullptr;
    REQUIRE(rs_session_get_snapshot(sess, &snap) == RS_OK);
    REQUIRE(snap != nullptr);
    CHECK(snap->connection_state == RS_CONN_OFFLINE);
    rs_session_snapshot_free(snap);

    // Trigger go_offline over IPC -> forwards RS_EVENT_STATE(manual_offline) back to client
    struct StatusWait {
        std::mutex mtx;
        std::condition_variable cv;
        bool done{false};
        rs_error_t err{RS_ERR_INTERNAL};
    } sw;

    rs_request_id_t req_id = 0;
    REQUIRE(rs_session_go_offline(
        sess,
        &req_id,
        [](rs_request_id_t, const rs_result_info_t* res, void* ctx) {
            auto* w = static_cast<StatusWait*>(ctx);
            std::lock_guard<std::mutex> lock(w->mtx);
            w->err = res ? res->error : RS_ERR_INTERNAL;
            w->done = true;
            w->cv.notify_all();
        },
        &sw) == RS_OK);
    CHECK(req_id != RS_REQUEST_ID_INVALID);

    {
        std::unique_lock<std::mutex> lock(sw.mtx);
        REQUIRE(sw.cv.wait_for(lock, std::chrono::seconds(3), [&]() { return sw.done; }));
        CHECK(sw.err == RS_OK);
    }

    {
        std::unique_lock<std::mutex> lock(ev_log.mtx);
        REQUIRE(ev_log.cv.wait_for(lock, std::chrono::seconds(3), [&]() {
            return !ev_log.reasons.empty();
        }));
        CHECK(ev_log.states.back() == RS_CONN_OFFLINE);
        CHECK(ev_log.reasons.back() == "manual_offline");
    }

    // Calling offline-rejected operations over IPC returns RS_ERR_NOT_ONLINE cleanly
    rs_request_id_t lib_req = 0;
    rs_library_fetch_request_t lib_cfg{};
    lib_cfg.header = RS_STRUCT_HEADER_INIT(rs_library_fetch_request_t);
    lib_cfg.page_size = 50;
    StatusWait lib_w;
    REQUIRE(rs_library_fetch(
        sess,
        &lib_cfg,
        &lib_req,
        [](rs_request_id_t, const rs_result_info_t* res, const rs_library_snapshot_t*, void* ctx) {
            auto* w = static_cast<StatusWait*>(ctx);
            std::lock_guard<std::mutex> lock(w->mtx);
            w->err = res ? res->error : RS_ERR_INTERNAL;
            w->done = true;
            w->cv.notify_all();
        },
        &lib_w) == RS_OK);
    {
        std::unique_lock<std::mutex> lock(lib_w.mtx);
        REQUIRE(lib_w.cv.wait_for(lock, std::chrono::seconds(3), [&]() { return lib_w.done; }));
        CHECK(lib_w.err == RS_ERR_NOT_ONLINE);
    }

    rs_session_destroy(sess);
    rs_runtime_destroy(rt);
    dispatcher->stop();
    server.stop();
    mgr->shutdown();
    ::unlink(sock_path.c_str());
}
#endif

TEST_CASE("RDSM install plan codec preserves optional bytes, depots and launch metadata") {
    rs_selected_depot_t depots[] = {{44, 43, 0x1234567887654321ULL, 987, 654}};
    rs_launch_entry_t launch[] = {{"test.exe", "-fixture", nullptr, "default", nullptr, "windows", "64"}};
    rs_install_plan_t plan{};
    plan.header = RS_STRUCT_HEADER_INIT(rs_install_plan_t);
    plan.app_id = 43;
    plan.platform = RS_PLATFORM_WINDOWS;
    plan.download_bytes = 987;
    plan.installed_bytes = 654;
    plan.required_bytes = 1111;
    plan.has_download_bytes = true;
    plan.available = true;
    plan.verified = true;
    plan.launch_metadata_available = true;
    plan.depot_count = 1;
    plan.launch_count = 1;
    plan.depots = depots;
    plan.launch_entries = launch;
    core::copy_bounded(plan.branch, "public");
    core::copy_bounded(plan.reason, "fixture");

    BinaryWriter out;
    REQUIRE(encode_install_plan(out, plan));
    BinaryReader input(out.data());
    WireInstallPlan decoded;
    REQUIRE(decode_install_plan(input, decoded));
    REQUIRE(input.at_end());
    CHECK(decoded.result.app_id == 43);
    CHECK(decoded.result.verified);
    CHECK(decoded.result.has_download_bytes);
    CHECK_FALSE(decoded.result.has_required_bytes);
    CHECK(decoded.result.required_bytes == 1111);
    REQUIRE(decoded.result.depot_count == 1);
    CHECK(decoded.result.depots[0].manifest_id == 0x1234567887654321ULL);
    REQUIRE(decoded.result.launch_count == 1);
    CHECK(std::string_view(decoded.result.launch_entries[0].executable) == "test.exe");
    CHECK(decoded.result.launch_entries[0].working_dir == nullptr);

    BinaryReader truncated(std::span<const uint8_t>(out.data()).first(out.data().size() - 1));
    WireInstallPlan invalid;
    CHECK_FALSE(decode_install_plan(truncated, invalid));
}

#if !defined(_WIN32)
TEST_CASE("RDSM streaming delivers ordered parts, terminal errors, timeout and disconnect") {
    int fd[2]{-1, -1};
    REQUIRE(make_test_socketpair(fd));
    const auto profile = make_uuid(0xa1);
    const auto secret = make_secret(0xa2);
    IpcServerConfig server_config;
    server_config.session_secret = secret;
    server_config.profile_uuid = profile;
    IpcServer server(server_config);
    auto cancel = std::make_shared<std::promise<void>>();
    auto cancellation = cancel->get_future();
    server.set_request_handler([cancel](const std::shared_ptr<IpcRequestContext>& request) {
        const std::array<uint8_t, 1> first{1}, second{2};
        request->reply_part(first);
        if (request->msg_type() == 1001) {
            request->reply(second);
        } else if (request->msg_type() == 1002) {
            request->reply_error(RS_ERR_NOT_AUTHORIZED, 15, RS_FAIL_REASON_NONE, 0, "offline_fixture");
        } else if (request->msg_type() == 1003) {
            request->set_cancel_handler([cancel] { cancel->set_value(); });
        }
    });
    REQUIRE(server.attach_transport(std::make_shared<PosixFdTransport>(fd[0], true)));

    IpcClientConfig client_config;
    client_config.session_secret = secret;
    client_config.profile_uuid = profile;
    IpcClient client(client_config);
    REQUIRE(client.attach_transport(std::make_shared<PosixFdTransport>(fd[1], true)));

    using Reply = std::pair<rs_error_t, std::vector<uint8_t>>;
    const auto run = [&](uint32_t operation, std::chrono::milliseconds timeout) {
        struct Flight {
            std::promise<void> first;
            std::promise<std::vector<Reply>> done;
            std::vector<Reply> parts;
        };
        auto flight = std::make_shared<Flight>();
        auto first = flight->first.get_future();
        auto done = flight->done.get_future();
        CHECK(client.send_streaming_request(operation, {},
            [flight](const auto& status, auto&& payload, bool final) {
                flight->parts.emplace_back(status.error, std::move(payload));
                if (flight->parts.size() == 1) flight->first.set_value();
                if (final) flight->done.set_value(std::move(flight->parts));
            }, timeout) != 0);
        return std::pair{std::move(first), std::move(done)};
    };

    auto [first_ok, good] = run(1001, std::chrono::seconds(2));
    REQUIRE(good.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(good.get() == std::vector<Reply>{{RS_OK, {1}}, {RS_OK, {2}}});

    auto [first_error, terminated] = run(1002, std::chrono::seconds(2));
    REQUIRE(terminated.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(terminated.get() == std::vector<Reply>{{RS_OK, {1}}, {RS_ERR_NOT_AUTHORIZED, {}}});

    auto [first_timeout, timed_out] = run(1003, std::chrono::milliseconds(300));
    REQUIRE(timed_out.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(timed_out.get() == std::vector<Reply>{{RS_OK, {1}}, {RS_ERR_TIMEOUT, {}}});
    REQUIRE(cancellation.wait_for(std::chrono::seconds(2)) == std::future_status::ready);

    auto [first_disconnect, disconnected] = run(1004, std::chrono::seconds(2));
    REQUIRE(first_disconnect.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    server.stop();
    REQUIRE(disconnected.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(disconnected.get() == std::vector<Reply>{{RS_OK, {1}}, {RS_ERR_DISCONNECTED, {}}});
}
#endif

#if defined(__APPLE__)
TEST_CASE("RDSM extension negotiation retains legacy handshake and surfaces offline core errors") {
    using namespace std::chrono_literals;
    const auto path = (std::filesystem::temp_directory_path() /
        ("rs_worker_" + std::to_string(::getpid()) + ".sock")).string();
    auto profile = make_uuid(0x71);
    auto secret = make_secret(0x72);

    IpcServerConfig server_config;
    server_config.profile_uuid = profile;
    server_config.session_secret = secret;
    IpcServer server(server_config);
    session::ProfileSessionConfig config;
    config.profile_uuid = profile;
    config.generation_uuid = make_uuid(0x73);
    config.ipc_socket_path = path;
    config.request_timeout_sec = 2;

    SUBCASE("Legacy peer without extension negotiation") {
        server.set_request_handler([](const std::shared_ptr<IpcRequestContext>& request) {
            BinaryWriter w;
            w.write_u32(1);
            w.write_u32(RS_ABI_VERSION);
            w.write_u64(1);
            w.write_u64(123);
            request->reply(w.data());
        });
        REQUIRE(server.start_listen(path));
        auto client = std::make_shared<IpcSessionClient>(config, secret, nullptr, nullptr, nullptr);
        REQUIRE(client->connect_and_handshake() == RS_OK);
        rs_request_id_t id = 12;
        auto callback = [](rs_request_id_t, const rs_result_info_t*, const rs_game_auth_result_t*, void*) {};
        CHECK(client->authorize_game(480, 0, &id, callback, nullptr) == RS_ERR_NOT_IMPLEMENTED);
        CHECK(id == RS_REQUEST_ID_INVALID);
        client->destroy();
    }

    SUBCASE("New dispatcher negotiates native extensions with no Steam connection") {
        session::RuntimeConfig settings;
        auto manager = std::make_shared<session::SessionManager>(settings, RS_LOG_WARN, nullptr, nullptr);
        rs_error_t error = RS_ERR_INTERNAL;
        auto dispatcher = IpcSessionDispatcher::create(manager, config, &server, &error);
        REQUIRE(dispatcher);
        REQUIRE(error == RS_OK);
        REQUIRE(server.start_listen(path));

        auto client = std::make_shared<IpcSessionClient>(config, secret, nullptr, nullptr, nullptr);
        REQUIRE(client->connect_and_handshake() == RS_OK);
        rs_request_id_t id = RS_REQUEST_ID_INVALID;
        std::promise<rs_error_t> ownership;
        auto outcome = ownership.get_future();
        auto complete = [](rs_request_id_t, const rs_result_info_t* result, const rs_game_auth_result_t* grant, void* context) {
            static_cast<std::promise<rs_error_t>*>(context)->set_value(grant || !result ? RS_ERR_INTERNAL : result->error);
        };
        REQUIRE(client->authorize_game(480, 0, &id, complete, &ownership) == RS_OK);
        REQUIRE(id != RS_REQUEST_ID_INVALID);
        REQUIRE(outcome.wait_for(2s) == std::future_status::ready);
        CHECK(outcome.get() == RS_ERR_NOT_ONLINE);

        std::promise<rs_error_t> invalid;
        auto invalid_result = invalid.get_future();
        REQUIRE(client->authorize_game(RS_APP_ID_INVALID, 0, &id, complete, &invalid) == RS_OK);
        REQUIRE(invalid_result.wait_for(2s) == std::future_status::ready);
        CHECK(invalid_result.get() == RS_ERR_INVALID_ARG);

        IpcClientConfig lower_config;
        lower_config.session_secret = secret;
        lower_config.profile_uuid = profile;
        IpcClient incompatible(lower_config);
        REQUIRE(incompatible.connect_endpoint(path));
        BinaryWriter handshake;
        handshake.write_u32(RS_ABI_VERSION_PACK(RS_ABI_VERSION_MAJOR + 1u, 0, 0));
        std::promise<rs_error_t> mismatched;
        auto mismatch = mismatched.get_future();
        REQUIRE(incompatible.send_request(static_cast<uint32_t>(IpcMsgType::Handshake), handshake.data(),
            [&](const auto& result, auto&&) { mismatched.set_value(result.error); }) != 0);
        REQUIRE(mismatch.wait_for(2s) == std::future_status::ready);
        CHECK(mismatch.get() == RS_ERR_ABI_MISMATCH);
        incompatible.close();
        client->destroy();
        dispatcher->stop();
        manager->shutdown();
    }
    server.stop();
}
#endif
