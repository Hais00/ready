// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Only this fixed-size message crosses the FEX boundary. Guest virtual
// addresses and opaque IDs are never used as native handles or callbacks.
enum {
    READY_LINUX_DEVICE = 1,
    READY_LINUX_TRANSFER = 2,
    READY_LINUX_VULKAN = 3,
    READY_LINUX_CUDA = 4, // ReadyLinuxCuda.h
};

struct ReadyLinuxMessage {
    uint32_t size;
    uint32_t operation;
    int32_t status;
    uint32_t value;
    uint32_t vendor;
    uint32_t device;
    uint32_t apiVersion;
    uint32_t reserved;
    union {
        char name[256];
        uint64_t args[32];
    };
};

// Valid on the calling guest thread only. LKD checks the Linux VMAs and
// catches copy faults. Neither this table nor a native address enters Wine.
struct ReadyLinuxMemory {
    int (*read)(uint64_t guest, void *target, size_t size);
    int (*write)(uint64_t guest, const void *source, size_t size);
    int64_t (*string)(uint64_t guest, char *target, size_t size);
};

struct ReadyLinuxSteamLibraries {
    const char *client;
    const char *dotnet;
    const char *worker;
};

// Host-only. The process key comes from the kernel peer identity and the
// live LKD family record. It never comes from a Vulkan command.
typedef int32_t (*ReadyLinuxChildDispatch)(void *context, uint64_t process,
                                         struct ReadyLinuxMessage *message,
                                         const struct ReadyLinuxMemory *memory);

// Optional owner-side read for coherent maps. The returned bytes are valid
// only on this dispatch thread until its next snapshot. No guest receives
// the address and each read still goes through LKD.
enum { READY_LINUX_SNAPSHOT_BYTES = 512 * 1024 };
typedef const void *(*ReadyLinuxSnapshot)(uint64_t guest, size_t count);
const void *ready_linux_child_snapshot_v1(uint64_t guest, size_t count);
// Called only on the dispatch thread. A detached worker must not leave
// the resident GPU waiting forever for a dead guest to submit a signal.
typedef int (*ReadyLinuxChildAlive)(void);
int ready_linux_child_alive_v1(void);

// Host-only cold mapping optimization. Arm returns a nonzero ticket for
// private shadow pages. A check returns a bit per unchanged snapshot block.
// Zero on any uncertainty always requires an ordinary checked copy.
enum { READY_LINUX_GUARD_ARM, READY_LINUX_GUARD_CHECK, READY_LINUX_GUARD_RELEASE };
typedef uint64_t (*ReadyLinuxGuard)(uint64_t guest, uint32_t bytes, uint32_t operation, uint64_t value);
uint64_t ready_linux_mapping_guard_v1(uint64_t guest, uint32_t bytes, uint32_t operation, uint64_t value);

struct ReadyLinuxSessionPaths {
    uint32_t size;
    uint32_t reserved;
    const char *ipc;
    const char *vulkan;
    const char *cwd;
    int (*cancelled)(void *context);
    // Optional private process and NT object namespace. Only the trusted
    // host creates it. Clients must use the exact same Wine and prefix.
    const char *family;
    uint32_t familyMode;
    // 1: no process of the family has graphics yet when the launch begins. The `vulkan`
    // callback then runs in whichever process calls it, with that process's memory, and
    // the host opens a driver there. There is no channel to the first process.
    uint32_t perProcess;
    const struct ReadyLinuxSteamLibraries *steam;
    ReadyLinuxChildDispatch childVulkan;
    // With perProcess only. A descendant that calls execve has written down what Linux keeps:
    // start this host again in this very process, in its 4 KiB layout, so that
    // it can call ready_linux_guest_again_v1. Returns only if it could not.
    void (*again)(void *context);
};
enum {
    READY_LINUX_FAMILY_PRIVATE,
    READY_LINUX_FAMILY_CREATE,
    READY_LINUX_FAMILY_JOIN,     // A client cannot wait on the provider's server.
    READY_LINUX_FAMILY_SERVE,    // Join the bootstrapped namespace and start its server.
};

// Host-only ABI. The session owns all strings and callbacks until run returns.
// root and wine are immutable for this owner. home and title are per launch.
struct ReadyLinuxLaunch {
    uint32_t size;
    uint32_t argc;
    uint32_t envc;
    uint32_t reserved;
    const char *root;
    const char *wine;
    const char *home;
    const char *title;
    const char *const *argv;
    const char *const *envp;
    void *context;
    int32_t (*dispatch)(void *context, struct ReadyLinuxMessage *message);
    int32_t (*vulkan)(void *context, struct ReadyLinuxMessage *message, const struct ReadyLinuxMemory *memory);
    const struct ReadyLinuxSessionPaths *session;
};

typedef int (*ReadyLinuxResidentRun)(const struct ReadyLinuxLaunch *);
typedef int (*ReadyLinuxResidentReserve)(void);
// Reserve address space only. Starts neither a guest nor a GPU.
int ready_linux_guest_reserve_v2(void);
int ready_linux_guest_release_v2(void);
// Hold only an inaccessible address reservation across changes of Wine
// backend while a resident display is running. No guest survives release.
typedef int (*ReadyLinuxDisplayWindow)(uint32_t hold);
int ready_linux_display_window_v1(uint32_t hold);
// Returns guest status 0...255 or a negative errno. No concurrent launches.
int ready_linux_guest_v2(const struct ReadyLinuxLaunch *launch);
// In a process started by `again`: goes on as the descendant of `owner` that it is. The launch
// is the owner's. Its arguments and environment are not read. Normally does not return.
typedef int (*ReadyLinuxResidentAgain)(const struct ReadyLinuxLaunch *, int32_t owner);
int ready_linux_guest_again_v1(const struct ReadyLinuxLaunch *launch, int32_t owner);

#ifdef __cplusplus
}
#endif
