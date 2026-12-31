// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ready::library {

constexpr size_t kControlPayload = 1024 * 1024;
constexpr const char *kClientArgument = "--ready-library-client";

struct SpawnOptions {
    std::string executable;
    std::vector<std::string> arguments;
    std::vector<std::string> environment;
    std::string workingDirectory;
    uint32_t width = 0, height = 0, refreshMilliHz = 0;
    // The client shows its own frames on the monitor, in the monitor's size. No
    // pixels are shared and the geometry above is not used.
    bool scanout = false;
    // Another program that starts the client as its own child: the owner of the
    // card, which accepts only its children. It gets these arguments, then the
    // client's path and arguments.
    std::string launcher;
    std::vector<std::string> launcherArguments;
    // The launcher asks an owner that already runs, as ReadyGPUOwner --join does. The
    // client is then a child of that owner, which is a child of this process and the
    // same program as the launcher.
    bool service = false;
};

struct ControlMessage {
    uint32_t kind = 0;
    std::string data;
};

enum class SendResult { accepted, wouldBlock, disconnected, invalid };

struct FrameView {
    // BGRA8 premultiplied. Only width * 4 bytes in each row are visible.
    const uint8_t *pixels = nullptr;
    uint32_t width = 0, height = 0, stride = 0;
    uint64_t sequence = 0;
    size_t size = 0;
    uint64_t revision = 0;
};

namespace detail { struct Mapping; struct Endpoint; }

class FrameLease {
public:
    FrameLease() = default;
    ~FrameLease();
    FrameLease(FrameLease &&) noexcept;
    FrameLease &operator=(FrameLease &&) noexcept;
    explicit operator bool() const noexcept { return !!mapping_; }
    FrameView view() const noexcept { return frame_; }
private:
    friend class OwnerChannel;
    FrameLease(std::shared_ptr<detail::Mapping>, FrameView);
    void release() noexcept;
    std::shared_ptr<detail::Mapping> mapping_;
    FrameView frame_;
};

// Use each endpoint on one serial executor. Drive pump on socket readability
// and on writability while wantsWrite() is true. Recheck wantsWrite() after
// pump, sendControl and publish. pump clears the output and processes a bounded
// batch. A false result marks EOF or a protocol error. The output can still
// contain complete messages read before that result. After each owner pump,
// acquireLatest can deliver a frame even when no control messages were received.
// Disable notifiers before close. A failed operation reserves the invalidated
// descriptor until close or destruction. After the last read or asynchronous upload,
// release the lease and check again for a frame published during that lease.
class OwnerChannel {
public:
    OwnerChannel();
    ~OwnerChannel();
    OwnerChannel(OwnerChannel &&) noexcept;
    OwnerChannel &operator=(OwnerChannel &&) noexcept;

    // Bounded startup handshake: 5 seconds, or 60 for a launcher. An empty executable uses the current image.
    // The environment is explicit. The client argument is inserted at argv[1].
    // The client ends when the channel does. A stuck one gets SIGTERM after 5 seconds
    // and SIGKILL after 10, except below a launcher that is not a service.
    static OwnerChannel spawn(const SpawnOptions &, std::string &error);
    explicit operator bool() const noexcept;
    int eventFd() const noexcept;
    bool wantsWrite() const noexcept;
    bool pump(std::vector<ControlMessage> &);
    SendResult sendControl(const ControlMessage &);
    // Reports whether a new frame can be leased without changing the mailbox.
    bool frameAvailable() const noexcept;
    FrameLease acquireLatest();
    // Processes started here that still run. One of them can own a card.
    static unsigned children() noexcept;
    void close() noexcept;
private:
    std::unique_ptr<detail::Endpoint> endpoint_;
};

class ClientChannel {
public:
    ClientChannel();
    ~ClientChannel();
    ClientChannel(ClientChannel &&) noexcept;
    ClientChannel &operator=(ClientChannel &&) noexcept;

    // A standalone helper supplies the trusted absolute owner image path. The
    // default is the current image and is intended for same-executable mode.
    static ClientChannel connectFromArguments(int argc, char *const *argv,
                                               std::string &error,
                                               const std::string &expectedOwnerExecutable = {});
    explicit operator bool() const noexcept;
    int eventFd() const noexcept;
    bool wantsWrite() const noexcept;
    bool pump(std::vector<ControlMessage> &);
    SendResult sendControl(const ControlMessage &);
    bool scanout() const noexcept;
    uint32_t width() const noexcept;
    uint32_t height() const noexcept;
    uint32_t refreshMilliHz() const noexcept;
    // The channel assigns its own sequence. A newer publication replaces an
    // unread frame. The producer always has a private slot available.
    bool publish(FrameView);
    void close() noexcept;
private:
    std::unique_ptr<detail::Endpoint> endpoint_;
};

} // namespace ready::library
