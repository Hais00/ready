// SPDX-License-Identifier: GPL-3.0-only
// A guest that shows pictures on time, then stops for reasons that are known. No driver.
#include "ReadyLinuxResident.h"
#include <stdint.h>
#include "ReadyVkCommands.h"
#ifdef __linux__
#define _GNU_SOURCE
#include "ReadyResidentThunk.h"
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
extern void ready_call(struct ReadyLinuxMessage *);
asm(".text\n.globl ready_call\nready_call:\n.byte 0x0f,0x3f\n.byte " READY_RESIDENT_ASM "\n");
static int vulkan(unsigned command, uint64_t value)
{
    struct ReadyLinuxMessage msg = {.size = sizeof(msg), .operation = READY_LINUX_VULKAN, .value = command, .args = {value}};
    ready_call(&msg);
    return msg.status;
}
static void rest(unsigned ms) { struct timespec t = {ms / 1000, ms % 1000 * 1000000}; nanosleep(&t, 0); }
static void show_each(unsigned ms, unsigned count) { while (count--) { rest(ms); if (vulkan(RVK_QueuePresentKHR, 0)) exit(3); } }
static void show(unsigned count) { show_each(4, count); }
static void play(void) { show(260); }
static volatile unsigned word;
static unsigned long futex(int op, unsigned value) { return syscall(SYS_futex, &word, op | FUTEX_PRIVATE_FLAG, value, 0, 0, 0); }
static void *wake(void *none)
{
    prctl(PR_SET_NAME, "waker");
    rest(*(unsigned *)none);
    word = 1;
    futex(FUTEX_WAKE, 1);
    return none;
}
static int wait_for_waker(unsigned ms)
{
    pthread_t thread;
    word = 0;
    if (pthread_create(&thread, 0, wake, &ms)) return 0;
    while (!word) futex(FUTEX_WAIT, 0);
    return !pthread_join(thread, 0);
}
// Reads a file that is not in memory, as one maps a program: every new part of it comes from the disk.
static int read_cold(unsigned ms)
{
    const size_t size = 512u << 20, step = 5u << 20 | 65536;
    const int fd = open("/game/cold", O_RDONLY);
    const volatile char *file = fd < 0 ? MAP_FAILED : mmap(0, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (file == MAP_FAILED) return 0;
    struct timespec from, now;
    clock_gettime(CLOCK_MONOTONIC, &from);
    size_t at = 0;
    unsigned sum = 0;
    do {
        sum += file[at = (at + step) % size];
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while ((now.tv_sec - from.tv_sec) * 1000 + (now.tv_nsec - from.tv_nsec) / 1000000 < ms);
    close(fd);
    return sum + 1;
}
static void *idle(void *none) { prctl(PR_SET_NAME, "idler"); pause(); return none; }
int main(int argc, char **argv)
{
    int ends[2];
    (void)argv;
    prctl(PR_SET_NAME, "pictures");
    if (argc > 1) { // a launcher shows pictures too, and ends when the next one is late already
        play();
        rest(60);
        return 0;
    }
    if (pipe(ends)) return 1;
    // The server of the game: another process, which answers late.
    const pid_t server = fork();
    if (!server) {
        char byte;
        prctl(PR_SET_NAME, "server");
        close(ends[1]);
        while (read(ends[0], &byte, 1) == 1) { rest(70); }
        _exit(0);
    }
    close(ends[0]);
    pthread_t thread;
    if (server < 0 || pthread_create(&thread, 0, idle, 0)) return 1;
    rest(400); // the idler is asleep since long
    play();
    // 1: a wait that another thread ends
    if (!wait_for_waker(90)) return 1;
    // 2: soon after it a sleep that nobody ends, and a short wait before that somebody did
    show(80);
    if (!wait_for_waker(3)) return 1;
    show(3);
    rest(110);
    play();
    // 3: work
    struct timespec from, now;
    clock_gettime(CLOCK_MONOTONIC, &from);
    volatile double sum = 0;
    do {
        for (int i = 0; i < 20000; ++i) sum += i * 0.5;
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while ((now.tv_sec - from.tv_sec) * 1000 + (now.tv_nsec - from.tv_nsec) / 1000000 < 70);
    play();
    // 4: a Vulkan command that takes long, while the server is busy too
    if (write(ends[1], "x", 1) != 1) return 1;
    if (vulkan(RVK_CreateGraphicsPipelines, 80)) return 3;
    play();
    // 5: a short one, which only a fast game has
    if (!wait_for_waker(22)) return 1;
    play();
    // 6: memory that comes from a disk
    if (!read_cold(70)) return 1;
    play();
    // 7 to 10: the first four of ten in a row
    for (int i = 0; i < 10; ++i) { rest(22); show(2); }
    play();
    // 11: a slower game has other stops: 26 ms are none, 72 are
    show_each(12, 120);
    rest(14);
    show_each(12, 80);
    rest(60);
    show_each(12, 80);
    close(ends[1]);
    // A guest cannot see what watches it.
    char name[64];
    for (int fd = 3; fd < 400; ++fd) {
        snprintf(name, sizeof(name), "/proc/self/fd/%d", fd);
        char target[256];
        const ssize_t n = readlink(name, target, sizeof(target) - 1);
        if (n > 0 && (target[n] = 0, strstr(target, "stall"))) return 4;
    }
    return getenv("READY_STALL_LOG") ? 5 : waitpid(server, 0, 0) == server ? 0 : 6;
}
#else
#include "ReadyWindowsHost.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
static int32_t callback(void *context, struct ReadyLinuxMessage *m, const struct ReadyLinuxMemory *memory)
{
    (void)memory;
    ++*(unsigned *)context;
    if (m->value == RVK_CreateGraphicsPipelines) usleep((useconds_t)m->args[0] * 1000);
    return 0;
}
static int32_t deny(void *context, struct ReadyLinuxMessage *m) { (void)context; (void)m; return -1; }
int main(int argc, const char *argv[])
{
    if (argc != 6 || ready_prepare_windows_host(argv[0], argv) || getpagesize() != 4096) return 1;
    void *host = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!host) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    ReadyLinuxResidentRun run = (ReadyLinuxResidentRun)dlsym(host, "ready_linux_guest_v2");
    ReadyLinuxResidentReserve release = (ReadyLinuxResidentReserve)dlsym(host, "ready_linux_guest_release_v2");
    if (!run || !release) return 3;
    unsigned calls = 0;
    const char *args[] = {"/game/stalls", "launcher"};
    const struct ReadyLinuxLaunch call = {sizeof(call), getenv("STALL_TEST_LAUNCHER") ? 2 : 1, 0, 0, argv[2], argv[3], argv[4],
                                          argv[5], args, NULL, &calls, deny, callback, NULL};
    const int status = run(&call);
    printf("READY_STALL_GUEST status=%d calls=%u released=%d\n", status, calls, release());
    return status ? 4 : 0;
}
#endif
