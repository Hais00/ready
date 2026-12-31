// SPDX-License-Identifier: GPL-3.0-only
/* A Linux title whose processes draw by themselves, as on Linux.
 *
 *   ReadyEngine --linux-title-host   runs Wine's first process, opens nothing of the card
 *     ├─ the launch                  checks the request, keeps its locks and says what to run
 *     ├─ wineserver, services …      copies of it, made by the guest's fork()
 *     └─ the game                    a copy too: its first Vulkan call opens the driver in it
 *
 * So a game stays the process that its launcher made, with everything the launcher did to
 * it. macOS allows frameworks in such a copy only if the original had not used them: the
 * host must not start a dispatch queue, a run loop, Metal or a driver, and must not even
 * load Qt, whose initializers are enough. Property lists, JSON, files, sockets and plain
 * threads are fine. So this module is only loaded in the copies. For the same reason a
 * process that a drawing one makes gets no driver. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What Ready wants, for the processes that draw. One writer, the host. Made before the
 * first copy, so every process sees the same. `change` is odd while the rest changes. */
typedef struct {
    uint32_t change, stop;
    uint32_t rate, chroma;
    double width, height; /* of the view in Ready's window */
    uint32_t counted, sensors;
    char counters[1024], layers[1024];
} ReadyLinuxFamilyState;

typedef struct {
    const char *contents, *generation;
    const void *request, *steam;
    size_t requestBytes, steamBytes;
    int pipes[2]; /* the Steam session, or -1 */
    ReadyLinuxFamilyState *state;
    int events; /* a datagram socket: lines for Ready, from any of the processes */
    int monitor;
    int apple; /* the Mac's own GPU, with nothing of a card */
    /* Called in the process that draws, on its own thread. The layer lives as long as the process. */
    void *owner;
    void *(*layer)(void *owner, double width, double height, uint32_t *context);
    void (*resize)(void *layer, double width, double height);
} ReadyLinuxFamily;

/* The launch. Runs until the title has ended. Each time Linux has to run something, a
 * ReadyLinuxOrder goes to `host` and the status comes back, an int32_t. */
typedef struct {
    uint32_t bytes, argc, envc, familyMode;
    uint32_t absent, reserved; /* a bit for each of the first strings that is not there */
} ReadyLinuxOrder;
enum { READY_LINUX_ORDER_BYTES = 8 << 20, READY_LINUX_ORDER_PATHS = 11 };
/* Then `bytes` of strings, each with its zero: root, wine, home, title, ipc, vulkan, cwd,
 * family, steam client, dotnet, worker, the arguments, the environment. */
int ready_linux_family_title_v1(const ReadyLinuxFamily *family, int host);
/* A Vulkan call of the guest, in the process that makes it and on its thread. */
struct ReadyLinuxMessage;
struct ReadyLinuxMemory;
int32_t ready_linux_family_vulkan_v1(const ReadyLinuxFamily *family, struct ReadyLinuxMessage *message,
                                     const struct ReadyLinuxMemory *memory);
/* In a process made for it: says the monitor's mode, waiting a while for a monitor. */
int ready_linux_family_mode_v1(const ReadyLinuxFamily *family);

#ifdef __cplusplus
}
#endif
