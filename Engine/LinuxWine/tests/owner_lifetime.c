// SPDX-License-Identifier: GPL-3.0-only
// CPU-only fixture. The owner has the same 4 KiB provisioning as Ready.
#include "ReadyLinuxResident.h"
#include "ReadyWindowsHost.h"
#include "ReadyLinuxFiles.h"
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t caught;
static void receive(int sig) { caught = sig; }
static int cancelled(void *context) { return context && access(context, F_OK) == 0; }
static int32_t deny(void *context, struct ReadyLinuxMessage *message)
{
    (void)context;
    (void)message;
    return -ENOTSUP;
}
struct Receipt {
    pid_t owner;
    _Atomic unsigned verified;
    ReadyLinuxSnapshot snapshot;
    ReadyLinuxChildAlive alive;
    ReadyLinuxGuard guard;
};
static int32_t verify_guard(void *opaque, struct ReadyLinuxMessage *message, const struct ReadyLinuxMemory *memory)
{
    struct Receipt *receipt = opaque;
    if (message->value != 0x47415244 || receipt->owner != getpid()) return -EINVAL;
    const uint64_t *a = message->args;
    if (a[2] == 100) {
        const uint8_t byte = (uint8_t)a[3];
        return memory->write(a[0], &byte, 1);
    }
    message->args[4] = receipt->guard(a[0], (uint32_t)a[1], (uint32_t)a[2], a[3]);
    return 0;
}
static int32_t verify_child(void *opaque, uint64_t key, struct ReadyLinuxMessage *message,
                            const struct ReadyLinuxMemory *memory)
{
    struct Receipt *result = opaque;
    if (message->value == 0x47415244 && result->alive()) return verify_guard(opaque, message, memory);
    unsigned char region[131099];
    char word[32];
    if (!result->alive() || (key >> 32) == (uint32_t)result->owner || getpid() != result->owner ||
        (uint32_t)key != message->args[2] || message->value != 0x52445931 ||
        memory->read(0, word, 1) == 0 || memory->write(UINT64_MAX, word, 1) == 0 ||
        memory->string(message->args[1], word, sizeof(word)) != 11 || strcmp(word, "Ready child") ||
        memory->read(message->args[0], region, sizeof(region))) return -EINVAL;
    if (result->snapshot(0, 1) || result->snapshot(message->args[0], READY_LINUX_SNAPSHOT_BYTES + 1)) return -EFAULT;
    const void *copy = result->snapshot(message->args[0], sizeof(region));
    if (!copy || memcmp(copy, region, sizeof(region))) return -EFAULT;
    for (size_t i = 0; i < sizeof(region); ++i) {
        if (region[i] != (unsigned char)i) return -EINVAL;
        region[i] ^= 0x5a;
    }
    if (memory->write(message->args[0], region, sizeof(region))) return -EIO;
    message->args[3] = 0x52445932;
    atomic_fetch_add(&result->verified, 1);
    return 0;
}

int main(int argc, const char *argv[])
{
    if ((argc < 8 || argc > 10) || ready_prepare_windows_host(argv[0], argv) || getpagesize() != 4096) return 1;
    void *host = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!host) return 2;
    ReadyLinuxResidentRun run = (ReadyLinuxResidentRun)dlsym(host, "ready_linux_guest_v2");
    ReadyLinuxResidentReserve release = (ReadyLinuxResidentReserve)dlsym(host, "ready_linux_guest_release_v2");
    ReadyLinuxDisplayWindow hold = (ReadyLinuxDisplayWindow)dlsym(host, "ready_linux_display_window_v1");
    if (!run || !release || !hold) return 3;
    if (argc == 9 && (!strcmp(argv[8], "wow64") || !strcmp(argv[8], "audio"))) {
        const int audio = !strcmp(argv[8], "audio");
        const char *args[] = {"/opt/wine/bin/wine", audio ? "Z:\\game\\audio.exe" : "Z:\\game\\parent64.exe"};
        const char *env[] = {"PATH=/opt/wine/bin:/usr/bin:/bin", "HOME=/home", "WINEDEBUG=-all",
                             "WINEPREFIX=/home/prefix-wow64", "WINE_HOST_PAGE_SIZE=4096", READY_LINUX_WINE_CTYPE,
                             "WINEDLLOVERRIDES=mscoree,mshtml=d;winemenubuilder.exe=d",
                             "WINE_OBELISK_SOCKET=/run/obelisk/wsd.sock"};
        const struct ReadyLinuxSessionPaths paths = {
            .size = sizeof(paths), .ipc = argv[6], .vulkan = argv[5], .cwd = "/"
        };
        const struct ReadyLinuxLaunch call = {sizeof(call), 2, sizeof(env) / sizeof(*env) - !audio, 0,
                                              argv[2], argv[3], argv[4], argv[5], args, env,
                                              NULL, deny, NULL, &paths};
        if (ready_prepare_linux_files()) return 23;
        const int status = run(&call);
        if (release() || status) {
            fprintf(stderr, "%s launch failed with guest status %d\n", audio ? "Audio" : "WoW64 child", status);
            return 24;
        }
        return 0;
    }
    if (argc == 9 && (!strcmp(argv[8], "code") || !strcmp(argv[8], "order"))) {
        // Translations of code that is no longer there must not run; the order of memory is the one x86 promises.
        const char *args[] = {!strcmp(argv[8], "code") ? "/game/reused-code" : "/game/memory-order"};
        const struct ReadyLinuxSessionPaths paths = {
            .size = sizeof(paths), .ipc = argv[6], .vulkan = argv[5], .cwd = "/"
        };
        const struct ReadyLinuxLaunch call = {sizeof(call), 1, 0, 0, argv[2], argv[3], argv[4],
                                              argv[5], args, NULL, NULL, deny, NULL, &paths};
        const int status = run(&call);
        if (release() || status) {
            fprintf(stderr, "%s status %d\n", args[0], status);
            return 25;
        }
        return 0;
    }
    if (argc == 9 && !strcmp(argv[8], "files")) {
        // Only this disposable, signed fixture starts with a Finder-sized soft limit.
        struct rlimit initial, adjusted, after;
        if (getrlimit(RLIMIT_NOFILE, &initial) || initial.rlim_max < 1024) return 20;
        initial.rlim_cur = 256;
        if (setrlimit(RLIMIT_NOFILE, &initial) || ready_prepare_linux_files() ||
            getrlimit(RLIMIT_NOFILE, &adjusted) || adjusted.rlim_cur < 1024 ||
            adjusted.rlim_max != initial.rlim_max || ready_prepare_linux_files()) return 21;
        const char *args[] = {"/game/open-files"};
        const struct ReadyLinuxSessionPaths paths = {
            .size = sizeof(paths), .ipc = argv[6], .vulkan = argv[5], .cwd = "/"
        };
        const struct ReadyLinuxLaunch call = {sizeof(call), 1, 0, 0, argv[2], argv[3], argv[4],
                                              argv[5], args, NULL, NULL, deny, NULL, &paths};
        const int status = run(&call);
        if (release() || status || getrlimit(RLIMIT_NOFILE, &after) ||
            adjusted.rlim_cur != after.rlim_cur || adjusted.rlim_max != after.rlim_max) return 22;
        return 0;
    }
    if (argc == 9) {
        struct Receipt receipt = {.owner = getpid(), .snapshot = (ReadyLinuxSnapshot)dlsym(host, "ready_linux_child_snapshot_v1")};
        receipt.alive = (ReadyLinuxChildAlive)dlsym(host, "ready_linux_child_alive_v1");
        receipt.guard = (ReadyLinuxGuard)dlsym(host, "ready_linux_mapping_guard_v1");
        if (!receipt.snapshot || receipt.snapshot(1, 1) || !receipt.alive || receipt.alive() || !receipt.guard ||
            receipt.guard(4096, READY_LINUX_SNAPSHOT_BYTES, READY_LINUX_GUARD_ARM, 1)) return 12;
        const char *args[] = {"/game/child-transport"};
        const struct ReadyLinuxSessionPaths paths = {.size = sizeof(paths), .ipc = argv[6], .vulkan = argv[5],
            .cwd = "/", .childVulkan = verify_child};
        const struct ReadyLinuxLaunch call = {sizeof(call), 1, 0, 0, argv[2], argv[3], argv[4],
                                              argv[5], args, NULL, &receipt, deny, verify_guard, &paths};
        const int status = run(&call);
        printf("READY_LINUX_CHILD pid=%d status=%d verified=%u\n", getpid(), status, atomic_load(&receipt.verified));
        return release() || status || atomic_load(&receipt.verified) != 8 ? 11 : 0;
    }
    if (argc == 10) {
        const int stop = !strcmp(argv[8], "cancel");
        const int detached = !strcmp(argv[8], "launcher");
        if (detached && hold(1)) return 18;
        char marker[4096];
        if (stop && snprintf(marker, sizeof(marker), "%s/close-request", argv[4]) >= (int)sizeof(marker)) return 14;
        const char *args[] = {"/opt/wine/bin/wine", "Z:\\game\\namespace.exe", argv[8], argv[9]};
        const char *env[] = {"PATH=/opt/wine/bin:/usr/bin:/bin", "HOME=/home", "WINEDEBUG=-all",
                             "WINEPREFIX=/home/prefix-vulkan", "WINE_HOST_PAGE_SIZE=4096", READY_LINUX_WINE_CTYPE,
                             "WINEDLLOVERRIDES=mscoree,mshtml=d;winemenubuilder.exe=d"};
        const struct ReadyLinuxSessionPaths paths = {
            .size = sizeof(paths), .ipc = argv[6], .vulkan = argv[5], .cwd = "/", .family = argv[7],
            .cancelled = stop || detached ? cancelled : NULL,
            .familyMode = !strcmp(argv[8], "first") ? READY_LINUX_FAMILY_CREATE : READY_LINUX_FAMILY_JOIN
        };
        const struct ReadyLinuxLaunch call = {sizeof(call), 4, sizeof(env) / sizeof(*env), 0,
                                              argv[2], argv[3], argv[4], argv[5], args, env,
                                              stop ? marker : NULL, deny, NULL, &paths};
        const uint64_t before = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        const int status = run(&call);
        if (detached && clock_gettime_nsec_np(CLOCK_MONOTONIC) - before < 6000000000ull) return 13;
        if (release() || (detached && hold(0)) || status != (stop ? -ECANCELED : 0)) {
            fprintf(stderr, "namespace role=%s status=%d\n", argv[8], status);
            return 10;
        }
        return 0;
    }
    const pid_t owner = getpid();
    const char *first = "set -eu; for dir in /tmp /dev/shm; do test ! -e $dir/previous; "
                        "echo $1 > $dir/previous; done";
    const char *repeat = "set -eu; for dir in /tmp /dev/shm; do read line < $dir/previous; "
                         "test \"$line\" = \"$1\"; done";
    const char *commands[] = {first, first, repeat, repeat, first};
    const char *env[] = {"PATH=/usr/bin:/bin", "HOME=/home"};
    struct rlimit original;
    if (getrlimit(RLIMIT_NOFILE, &original) || signal(SIGUSR2, receive) == SIG_ERR) return 4;
    umask(0077);
    for (unsigned i = 0; i < 5; i++) {
        if (i == 1 && (hold(2) != -EINVAL || hold(1) || hold(1) != -EBUSY)) return 16;
        const char *cmd[] = {"/bin/sh", "-c", commands[i], "ready", i & 1 ? "B" : "A"};
        const char *scope = i == 4 ? argv[7] : argv[5 + (i & 1)];
        const struct ReadyLinuxSessionPaths paths = {
            .size = sizeof(paths), .ipc = scope, .vulkan = argv[4], .cwd = "/"
        };
        struct ReadyLinuxLaunch call = {sizeof(call), 5, 2, 0, argv[2], argv[3], argv[4],
                                        argv[4], cmd, env, NULL, deny, NULL, &paths};
        int status = run(&call);
        if (i == 4 ? status >= 0 : status != 0) {
            fprintf(stderr, "owner step=%u status=%d\n", i, status);
            return 5;
        }
        if (release() || getpid() != owner || umask(0077) != 0077) return 6;
        if (i == 2 && (hold(0) || hold(0) != -EINVAL)) return 17;
        struct rlimit now;
        if (getrlimit(RLIMIT_NOFILE, &now) || original.rlim_cur != now.rlim_cur ||
            original.rlim_max != now.rlim_max) return 7;
        if (getenv("LKD_FAMSVC_DIR") || getenv("LKD_FAMSVC_FD") || getenv("LKD_FAMILY_FD")) return 8;
        caught = 0;
        if (raise(SIGUSR2) || caught != SIGUSR2) return 9;
    }
    printf("READY_LINUX_OWNER pid=%d page=%d launches=4 rejected=1 isolated=1 restored=1\n", owner, getpagesize());
    return 0;
}
