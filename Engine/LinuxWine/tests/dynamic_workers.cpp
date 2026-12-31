// SPDX-License-Identifier: GPL-3.0-only
// Darwin-only transport test. The synthetic LKD address space has one word.
// Build with clang++ -std=c++17 -fno-exceptions dynamic_workers.cpp
#include "../bridge/ReadyLinuxResident.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

static int lkd_user_read(uint64_t a, void *target, size_t count)
{
    if (a != 4096 || count != 4) return -EFAULT;
    const uint32_t word = 42;
    std::memcpy(target, &word, count);
    return 0;
}
static int lkd_user_write(uint64_t, const void *, size_t) { return -EFAULT; }
static int lkd_user_strn(uint64_t, char *, size_t) { return -EFAULT; }
extern "C" uint64_t ready_lkd_owned_child(pid_t host) { return host == getpid() ? 1 : 0; }
extern "C" uint64_t ready_lkd_mapping(uint64_t, uint64_t, unsigned, uint64_t) { return 0; }
#include "../bridge/ReadyLinuxChild.inc"

int main()
{
    alarm(30);
    ReadyChildServer server;
    std::atomic<int> overflow{0}, finished{0};
    assert(server.start(&overflow, [](void *p, uint64_t key, ReadyLinuxMessage *, const ReadyLinuxMemory *memory) -> int32_t {
        assert(key == 1);
        uint32_t word = 0;
        if (const void *bytes = ready_linux_child_snapshot_v1(4096, sizeof(word))) {
            std::memcpy(&word, bytes, sizeof(word));
        } else {
            assert(memory->read(4096, &word, sizeof(word)) == 0);
            ++*static_cast<std::atomic<int> *>(p);
        }
        assert(word == 42);
        return 42;
    }));
    constexpr int clients = 72;
    std::vector<std::thread> active;
    for (int i = 0; i < clients; ++i) {
        active.emplace_back([&] {
            ReadyLinuxMessage command{}, result{};
            command.operation = READY_LINUX_VULKAN;
            command.size = sizeof(command);
            assert(readyChildCommand(command, result) && result.status == 42);
            ++finished;
            while (finished < clients) usleep(1000);
        });
    }
    for (auto &t : active) t.join();
    server.stop();
    assert(overflow == clients - sharedSlots);
    std::printf("PASS workers=%d shared=%u stream=%d\n", clients, sharedSlots, int(overflow));
}
