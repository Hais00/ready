// SPDX-License-Identifier: GPL-3.0-only
// Cross-architecture Wine test owner (4 KiB) and normal Darwin producer
// (16 KiB). Uses only the real library channel, without Qt or device access.
#include "../ReadyLibraryChannel.h"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <libproc.h>
#include <poll.h>
#include <unistd.h>

namespace {
using namespace ready::library;
constexpr unsigned width = 1680, height = 1053, stride = width * 4;
constexpr size_t bytes = size_t(stride) * height;
constexpr unsigned iterations = 5;

template <class Side> bool receive(Side &side, std::vector<ControlMessage> &messages)
{
    pollfd event{side.eventFd(), short(POLLIN | (side.wantsWrite() ? POLLOUT : 0)), 0};
    int ready;
    do { ready = poll(&event, 1, 5000); } while (ready < 0 && errno == EINTR);
    return ready > 0 && side.pump(messages);
}
} // namespace

#ifdef READY_LIBRARY_WINE_TEST
int ready_test_library_pages()
{
    char owner[PROC_PIDPATHINFO_MAXSIZE], child[PATH_MAX];
    if (getpagesize() != 4096 || proc_pidpath(getpid(), owner, sizeof(owner)) <= 0 ||
        !realpath("./library-page-client", child)) return 1;
    SpawnOptions options;
    options.executable = child;
    options.arguments = {owner};
    options.width = width;
    options.height = height;
    options.refreshMilliHz = 119993;
    std::string error;
    auto channel = OwnerChannel::spawn(options, error);
    if (!channel) { std::fprintf(stderr, "RK_PAGE connection failed: %s\n", error.c_str()); return 2; }
    std::vector<ControlMessage> messages;
    unsigned remote = 0;
    for (unsigned i = 1; i <= iterations; ++i) {
        if (channel.sendControl({1, std::to_string(i)}) != SendResult::accepted) return 3;
        while (!channel.frameAvailable() || !remote) {
            if (!receive(channel, messages)) return 4;
            for (const auto &message : messages) {
                if (remote || message.kind != 2 || message.data != "16384") return 5;
                remote = 16384;
            }
        }
        auto lease = channel.acquireLatest();
        const auto frame = lease.view();
        if (!lease || frame.revision != i || frame.sequence != i || frame.width != width ||
            frame.height != height || frame.stride != stride || frame.size != bytes) return 6;
        for (size_t j = 0; j < bytes; ++j)
            if (frame.pixels[j] != uint8_t(i + j * 13)) return 7;
    }
    channel.close();
    std::fprintf(stderr, "RK_LIBRARY_PAGES owner=%d client=%u width=%u height=%u frames=%u bytes=%zu\n",
                 getpagesize(), remote, width, height, iterations, bytes * iterations);
    return 0;
}
#else
int main(int argc, char **argv)
{
    if (argc != 3 || getpagesize() != 16384) return 1;
    std::string error;
    auto channel = ClientChannel::connectFromArguments(argc, argv, error, argv[2]);
    if (!channel || channel.width() != width || channel.height() != height) return 2;
    if (channel.sendControl({2, std::to_string(getpagesize())}) != SendResult::accepted) return 3;
    std::vector<uint8_t> pixels(bytes);
    std::vector<ControlMessage> messages;
    unsigned n = 0;
    while (receive(channel, messages)) {
        for (const auto &message : messages) {
            if (message.kind != 1 || ++n > iterations || message.data != std::to_string(n)) return 4;
            for (size_t j = 0; j < bytes; ++j) pixels[j] = uint8_t(n + j * 13);
            if (!channel.publish({pixels.data(), width, height, stride, 0, bytes, n})) return 5;
        }
    }
    return n == iterations ? 0 : 6;
}
#endif
