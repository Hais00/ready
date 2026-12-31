// SPDX-License-Identifier: GPL-3.0-only
// Original CPU-only producer and consumer. No graphics or external service.
#include "../ReadyLibraryChannel.h"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace ready::library;
using namespace std::chrono_literals;

namespace {
constexpr uint32_t width = 17, height = 13, stride = 83;
constexpr uint64_t revisionOffset = 100;
constexpr unsigned lastFrame = 10000;
constexpr uint32_t hello = 1, burst = 2, done = 3, crash = 4, bulk = 5;

template<class Endpoint>
void waitEvent(Endpoint &endpoint)
{
    pollfd event{endpoint.eventFd(), static_cast<short>(POLLIN | (endpoint.wantsWrite() ? POLLOUT : 0)), 0};
    int ready;
    do { ready = poll(&event, 1, 4000); } while (ready < 0 && errno == EINTR);
    assert(ready == 1);
}

uint8_t pixel(unsigned frame, unsigned x, unsigned y)
{
    return x % 4 == 3 ? 255 : static_cast<uint8_t>((frame + x * 5 + y * 11) & 255);
}

void fill(std::vector<uint8_t> &pixels, unsigned number)
{
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width * 4; ++x)
            pixels[y * stride + x] = pixel(number, x, y);
}

void verify(const FrameLease &lease)
{
    const auto frame = lease.view();
    assert(frame.width == width && frame.height == height && frame.stride == 128);
    assert(frame.size == frame.stride * frame.height);
    assert(frame.revision == frame.sequence + revisionOffset);
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width * 4; ++x)
            assert(frame.pixels[y * frame.stride + x] == pixel(frame.sequence, x, y));
}

void publish(ClientChannel &client, std::vector<uint8_t> &pixels, unsigned number)
{
    fill(pixels, number);
    assert(client.publish({pixels.data(), width, height, stride, 0, pixels.size(), revisionOffset + number}));
}

int clientMain(int argc, char **argv)
{
    std::string error;
    const std::string last = argv[argc - 1];
    const bool stuck = !last.rfind("stuck", 0);
    auto client = ClientChannel::connectFromArguments(argc, argv, error, argc - stuck > 2 ? argv[2] : "");
    if (!client) { std::fprintf(stderr, "%s\n", error.c_str()); return 5; }
    assert(client.width() == width && client.height() == height && client.refreshMilliHz() == 59940);
    assert(!client.publish({}));
    std::vector<uint8_t> pixels(stride * height);
    publish(client, pixels, 1);
    if (last == "stuck-deaf") signal(SIGTERM, SIG_IGN);
    assert(client.sendControl({hello, std::to_string(getpid())}) == SendResult::accepted);
    while (stuck) pause();
    std::this_thread::sleep_for(300ms);
    std::vector<ControlMessage> messages;
    unsigned bulkCount = 0, number = 1;
    for (;;) {
        waitEvent(client);
        if (!client.pump(messages)) return 0;
        for (const auto &message : messages) {
            switch (message.kind) {
            case burst: {
                const auto target = static_cast<unsigned>(std::stoul(message.data));
                while (number < target) publish(client, pixels, ++number);
                assert(client.sendControl({done, std::to_string(target)}) == SendResult::accepted);
                break;
            }
            case crash:
                assert(client.sendControl({done, "last before EOF"}) == SendResult::accepted);
                _exit(17);
            case bulk:
                assert(message.data.size() == kControlPayload && message.data[0] == char(bulkCount));
                assert(std::all_of(message.data.begin() + 1, message.data.end(),
                                   [](char value) { return value == '\n'; }));
                assert(client.sendControl({bulk, std::to_string(bulkCount++)}) == SendResult::accepted);
                break;
            default: assert(false);
            }
        }
    }
}

OwnerChannel start(const char *ownerPath, const char *helperPath)
{
    SpawnOptions options;
    if (helperPath) {
        options.executable = helperPath;
        options.arguments = {ownerPath};
    }
    options.width = width;
    options.height = height;
    options.refreshMilliHz = 59940;
    options.workingDirectory = "/tmp";
    std::string error;
    auto owner = OwnerChannel::spawn(options, error);
    if (!owner) std::fprintf(stderr, "%s\n", error.c_str());
    assert(owner && error.empty());
    return owner;
}

void checkReaped(pid_t pid, int expectedExit)
{
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    while (std::chrono::steady_clock::now() < deadline) {
        siginfo_t info{};
        if (waitid(P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT) < 0) {
            assert(errno == ECHILD);
            return;
        }
        if (info.si_pid == pid) assert(info.si_code == CLD_EXITED && info.si_status == expectedExit);
        std::this_thread::sleep_for(2ms);
    }
    assert(false);
}

pid_t initialFrame(OwnerChannel &owner, FrameLease &lease)
{
    std::vector<ControlMessage> messages;
    while (!lease) {
        waitEvent(owner);
        assert(owner.pump(messages));
        if (owner.frameAvailable()) {
            assert(owner.frameAvailable());
            lease = owner.acquireLatest();
            assert(lease);
        }
    }
    verify(lease);
    assert(lease.view().sequence == 1 && !owner.frameAvailable() && !owner.acquireLatest());
    for (;;) {
        for (const auto &message : messages)
            if (message.kind == hello) return static_cast<pid_t>(std::stol(message.data));
        waitEvent(owner);
        assert(owner.pump(messages));
    }
}

void exercise(const char *ownerPath, const char *helperPath)
{
    auto owner = start(ownerPath, helperPath);
    FrameLease first;
    const pid_t pid = initialFrame(owner, first);

    assert(owner.sendControl({0, "invalid"}) == SendResult::invalid);
    assert(owner.sendControl({burst, std::to_string(lastFrame)}) == SendResult::accepted);
    ControlMessage payload{bulk, std::string(kControlPayload, '\n')};
    unsigned enqueued = 0;
    for (; enqueued < 20; ++enqueued) {
        payload.data[0] = static_cast<char>(enqueued);
        const auto result = owner.sendControl(payload);
        if (result == SendResult::wouldBlock) break;
        assert(result == SendResult::accepted);
    }
    assert(enqueued > 0 && enqueued < 20);

    bool complete = false;
    unsigned replies = 0;
    std::vector<ControlMessage> messages;
    while (!complete || replies < enqueued) {
        waitEvent(owner);
        assert(owner.pump(messages));
        verify(first);
        assert(!owner.frameAvailable() && !owner.acquireLatest());
        for (const auto &message : messages) {
            if (message.kind == done) {
                complete = message.data == std::to_string(lastFrame);
            } else {
                assert(message.kind == bulk && message.data == std::to_string(replies++));
            }
        }
    }

    first = {};
    assert(owner.frameAvailable());
    auto latest = owner.acquireLatest();
    assert(latest && latest.view().sequence == lastFrame);
    verify(latest);
    latest = {};
    assert(!owner.frameAvailable());
    assert(owner.sendControl({burst, std::to_string(2 * lastFrame)}) == SendResult::accepted);
    complete = false;
    uint64_t sequence = lastFrame;
    while (!complete || sequence != 2 * lastFrame) {
        waitEvent(owner);
        assert(owner.pump(messages));
        if (auto lease = owner.acquireLatest()) {
            verify(lease);
            assert(lease.view().sequence > sequence);
            sequence = lease.view().sequence;
            latest = std::move(lease);
        }
        for (const auto &message : messages)
            complete = message.kind == done && message.data == std::to_string(2 * lastFrame);
        if (sequence != 2 * lastFrame) latest = {};
    }
    const int watched = owner.eventFd();
    assert(owner.sendControl({crash, {}}) == SendResult::accepted);
    bool finalMessage = false;
    for (;;) {
        waitEvent(owner);
        const bool connected = owner.pump(messages);
        for (const auto &message : messages)
            finalMessage |= message.kind == done && message.data == "last before EOF";
        if (!connected) break;
    }
    assert(finalMessage);
    assert(!owner && !owner.frameAvailable() && !owner.acquireLatest() && owner.eventFd() == -1);
    assert(fcntl(watched, F_GETFD) >= 0);
    checkReaped(pid, 17);
    verify(latest);
    owner.close();
    assert(fcntl(watched, F_GETFD) < 0 && errno == EBADF);

    auto replacement = start(ownerPath, helperPath);
    FrameLease next;
    const pid_t nextPid = initialFrame(replacement, next);
    assert(nextPid != pid);
    verify(latest);
    replacement.close();
    checkReaped(nextPid, 0);
    verify(next);
}

// A client that no longer looks at its channel must not keep its owner waiting for ever.
void endStuck(const char *ownerPath, const char *helperPath)
{
    OwnerChannel owners[2];
    pid_t pids[2];
    for (unsigned i = 0; i < 2; ++i) {
        SpawnOptions options;
        if (helperPath) {
            options.executable = helperPath;
            options.arguments = {ownerPath};
        }
        options.arguments.push_back(i ? "stuck-deaf" : "stuck");
        options.width = width;
        options.height = height;
        options.refreshMilliHz = 59940;
        std::string error;
        owners[i] = OwnerChannel::spawn(options, error);
        assert(owners[i]);
        FrameLease first;
        pids[i] = initialFrame(owners[i], first);
    }
    assert(OwnerChannel::children() == 2);
    const auto began = std::chrono::steady_clock::now();
    for (auto &owner : owners) owner.close();
    const double limits[2][2] = {{4.5, 8}, {9.5, 14}};
    for (unsigned i = 0; i < 2; ++i) {
        while (OwnerChannel::children() > 1 - i) {
            assert(std::chrono::steady_clock::now() - began < 20s);
            std::this_thread::sleep_for(5ms);
        }
        const double after = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
        assert(after > limits[i][0] && after < limits[i][1]);
        assert(kill(pids[i], 0) < 0 && errno == ESRCH);
    }
}

// ReadyGPUOwner's two parts in the smallest form: "service" starts what "join" asks for
// through a FIFO, as its own child, and "join" lives as long as that child.
extern "C" char **environ;

pid_t run(std::vector<std::string> words, char **env)
{
    std::vector<char *> args;
    for (auto &word : words) args.push_back(word.data());
    args.push_back(nullptr);
    pid_t pid = -1;
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addinherit_np(&actions, 2);
    assert(!posix_spawn(&pid, args[0], &actions, &attributes, args.data(), env));
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    return pid;
}

int launcherMain(int argc, char **argv)
{
    const std::string kind = argv[1], fifo = argv[2];
    if (kind == "nested") { // a service that is not a child of the library's owner
        int status = 0;
        const pid_t pid = run({argv[0], "service", fifo}, environ);
        waitpid(pid, &status, 0);
        return 0;
    }
    if (kind == "join") {
        std::string request;
        for (int i = 3; i < argc; ++i) request += std::string(argv[i]) + '\0';
        request += '\0';
        for (char **entry = environ; *entry; ++entry) request += std::string(*entry) + '\0';
        const int fd = open(fifo.c_str(), O_WRONLY);
        assert(fd >= 0 && write(fd, request.data(), request.size()) == static_cast<ssize_t>(request.size()));
        close(fd);
        char none;
        const int ended = open((fifo + ".ended").c_str(), O_RDONLY);
        return ended < 0 || read(ended, &none, 1) ? 1 : 0;
    }
    std::string request(65536, '\0');
    const int fd = open(fifo.c_str(), O_RDONLY);
    size_t used = 0;
    for (ssize_t n; (n = read(fd, request.data() + used, request.size() - used)) > 0;) used += static_cast<size_t>(n);
    std::vector<std::string> words;
    std::vector<char *> env;
    size_t at = 0;
    for (; request[at]; at += std::strlen(&request[at]) + 1) words.emplace_back(&request[at]);
    for (++at; at < used; at += std::strlen(&request[at]) + 1) env.push_back(&request[at]);
    env.push_back(nullptr);
    int status = 0;
    waitpid(run(words, env.data()), &status, 0);
    close(open((fifo + ".ended").c_str(), O_WRONLY));
    return 0;
}

void throughService(const char *self, const char *helper)
{
    char folder[] = "/tmp/ready-service.XXXXXX";
    assert(mkdtemp(folder));
    const std::string fifo = std::string(folder) + "/ask";
    assert(!mkfifo(fifo.c_str(), 0600) && !mkfifo((fifo + ".ended").c_str(), 0600));
    const auto attempt = [&](const char *kind, const char *service, bool declared) {
        const pid_t pid = run({service, kind, fifo}, environ);
        SpawnOptions options;
        options.executable = self;
        options.width = width;
        options.height = height;
        options.refreshMilliHz = 59940;
        options.launcher = self;
        options.launcherArguments = {"join", fifo};
        options.service = declared;
        std::string error;
        auto owner = OwnerChannel::spawn(options, error);
        if (owner) {
            FrameLease first;
            const pid_t client = initialFrame(owner, first);
            assert(client != pid);
        }
        const bool accepted = static_cast<bool>(owner);
        assert(accepted == error.empty());
        owner.close();
        int status = 0;
        assert(waitpid(pid, &status, 0) == pid && !status);
        return accepted;
    };
    assert(attempt("service", self, true));
    assert(!attempt("service", self, false)); // not announced: only the launcher's child may come
    assert(!attempt("nested", self, true));   // the service is somebody else's child
    if (helper) assert(!attempt("service", helper, true)); // the service is another program
    unlink(fifo.c_str());
    unlink((fifo + ".ended").c_str());
    rmdir(folder);
}

} // namespace

int main(int argc, char **argv)
{
    if (argc > 2 && (!std::strcmp(argv[1], "service") || !std::strcmp(argv[1], "join") || !std::strcmp(argv[1], "nested")))
        return launcherMain(argc, argv);
    if (argc > 1 && std::string(argv[1]) == kClientArgument) {
        if (argc > 2 && std::string(argv[2]) == "exit-at-launch") return 19;
        return clientMain(argc, argv);
    }
    SpawnOptions invalid;
    invalid.width = 8192;
    invalid.height = 8192;
    invalid.refreshMilliHz = 60000;
    std::string error;
    assert(!OwnerChannel::spawn(invalid, error) && !error.empty());
    SpawnOptions prematureExit;
    prematureExit.width = width;
    prematureExit.height = height;
    prematureExit.refreshMilliHz = 59940;
    prematureExit.arguments = {"exit-at-launch"};
    const auto start = std::chrono::steady_clock::now();
    assert(!OwnerChannel::spawn(prematureExit, error) && !error.empty());
    assert(std::chrono::steady_clock::now() - start < 3s);

    if (argc > 1) {
        // The helper deliberately trusts its own signing hash for the owner.
        SpawnOptions wrongIdentity = prematureExit;
        wrongIdentity.executable = argv[1];
        wrongIdentity.arguments.clear();
        assert(!OwnerChannel::spawn(wrongIdentity, error) && !error.empty());
    }
    exercise(argv[0], argc > 1 ? argv[1] : nullptr);
    throughService(argv[0], argc > 1 ? argv[1] : nullptr);
    endStuck(argv[0], argc > 1 ? argv[1] : nullptr);
    std::printf("library channel: mailbox, backpressure, metadata, EOF and child recovery passed\n");
    return 0;
}
