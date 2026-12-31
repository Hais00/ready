// SPDX-License-Identifier: GPL-3.0-only
// Native control of the current v2 socket transport, independent of the
// separately tested FEX v1 guest. LKD memory callbacks below accept only
// the two fixed test spans. No host address is sent over the socket.
#include "../bridge/ReadyLinuxResident.h"
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char **environ;
extern "C" int ready_lab_exercise(void);
namespace {
constexpr uint64_t region = 65536, label = 1024, size = 131099;
constexpr unsigned workers = 40;
thread_local void *bytes;
thread_local const char *name;
std::atomic<pid_t> children[2]{};
std::atomic<unsigned> arrived{}, fallback{}, complete{};
std::mutex lock;
std::condition_variable cv;

bool inside(uint64_t a, size_t n) { return bytes && a >= region && n <= size && a - region <= size - n; }
int lkd_user_read(uint64_t a, void *target, size_t count)
{
    if (!inside(a, count)) return -EFAULT;
    memcpy(target, static_cast<char *>(bytes) + (a - region), count);
    return 0;
}
int lkd_user_write(uint64_t a, const void *input, size_t count)
{
    if (!inside(a, count)) return -EFAULT;
    memcpy(static_cast<char *>(bytes) + (a - region), input, count);
    return 0;
}
int64_t lkd_user_strn(uint64_t a, char *out, size_t count)
{
    if (a != label || !name || count < 12) return -EFAULT;
    memcpy(out, name, 12);
    return 11;
}
}
#include "../bridge/ReadyLinuxChild.inc"

extern "C" uint64_t ready_lkd_owned_child(pid_t pid)
{
    for (auto &live : children)
        if (pid > 0 && pid == live.load()) return uint64_t(uint32_t(pid)) * 0x100000001ull;
    return 0;
}

extern "C" uint64_t ready_lkd_mapping(uint64_t, uint64_t, unsigned, uint64_t) { return 0; }
extern "C" void ready_call(ReadyLinuxMessage *call)
{
    if (call->operation != READY_LINUX_VULKAN) { call->status = -EINVAL; return; }
    ReadyLinuxMessage input = *call, output{};
    bytes = reinterpret_cast<void *>(call->args[0]);
    name = reinterpret_cast<const char *>(call->args[1]);
    input.args[0] = region;
    input.args[1] = label;
    assert(readyChildCommand(input, output));
    call->args[3] = output.args[3];
    call->status = output.status;
    bytes = nullptr;
    name = nullptr;
}

static int32_t dispatch(void *, uint64_t key, ReadyLinuxMessage *call, const ReadyLinuxMemory *memory)
{
    assert(key && uint32_t(key) == call->args[2] && ready_linux_child_alive_v1());
    {
        std::unique_lock<std::mutex> guard(lock);
        ++arrived;
        cv.notify_all();
        assert(cv.wait_for(guard, std::chrono::seconds(15), [] { return arrived == workers * 2; }));
    }
    if (!childView) ++fallback;
    std::vector<unsigned char> data(size);
    char text[32]{};
    assert(call->value == 0x52445931 && call->args[0] == region && call->args[1] == label);
    assert(memory->read(0, text, 1) == -EFAULT && memory->write(UINT64_MAX, text, 1) == -EFAULT);
    assert(memory->string(label, text, sizeof(text)) == 11 && !strcmp(text, "Ready child"));
    assert(!memory->read(region, data.data(), data.size()));
    for (size_t i = 0; i < size; ++i) {
        assert(data[i] == uint8_t(i));
        data[i] ^= 0x5a;
    }
    assert(!memory->write(region, data.data(), data.size()));
    call->args[3] = 0x52445932;
    ++complete;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        readyGraphicsChannel = 3;
        char go;
        assert(read(4, &go, 1) == 1 && go == 1);
        close(4);
        std::vector<std::thread> active;
        for (unsigned i = 0; i < workers; ++i) active.emplace_back([] { assert(!ready_lab_exercise()); });
        for (auto &job : active) job.join();
        close(3);
        return 0;
    }
    ReadyChildServer server;
    assert(server.start(nullptr, dispatch));
    int writers[2];
    for (int i = 0; i < 2; ++i) {
        int fds[2];
        assert(!pipe(fds));
        writers[i] = fds[1];
        posix_spawn_file_actions_t actions;
        posix_spawnattr_t attr;
        assert(!posix_spawn_file_actions_init(&actions) && !posix_spawnattr_init(&attr));
        assert(!posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT));
        assert(!posix_spawn_file_actions_adddup2(&actions, readyGraphicsChannel, 3));
        assert(!posix_spawn_file_actions_adddup2(&actions, fds[0], 4));
        assert(!posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO));
        char label[] = "controlled-child";
        char *args[] = {argv[0], label, nullptr};
        pid_t pid;
        assert(!posix_spawn(&pid, argv[0], &actions, &attr, args, environ));
        children[i] = pid;
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&actions);
        close(fds[0]);
    }
    for (int fd : writers) { assert(write(fd, "\1", 1) == 1); close(fd); }
    for (auto &pid : children) {
        int status = 0;
        assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        pid = 0;
    }
    server.stop();
    assert(complete == workers * 2 && fallback == workers * 2 - sharedSlots);
    printf("CHILD workers=%u no_shared_slot=%u each_way=%llu\n", complete.load(), fallback.load(), size);
}
