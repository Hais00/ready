// SPDX-License-Identifier: GPL-3.0-only
// The same public wire format is exercised by an ELF and a Win64 image.
#include "ReadyLinuxResident.h"
#include "ReadyResidentThunk.h"
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(struct ReadyLinuxMessage) == 288, "resident ABI");
__attribute__((sysv_abi)) void ready_call(struct ReadyLinuxMessage *);
asm(".text\n.globl ready_call\nready_call:\n.byte 0x0f,0x3f\n.byte " READY_RESIDENT_ASM "\n");

static int query(void)
{
    struct ReadyLinuxMessage device = {sizeof(device), READY_LINUX_DEVICE, -1};
    ready_call(&device);
    if (device.status || device.size != sizeof(device) || !device.vendor || !device.device ||
        !device.apiVersion || !device.name[0] || !memchr(device.name, 0, sizeof(device.name))) return 40;
    struct ReadyLinuxMessage invalid = {sizeof(invalid) - 1, READY_LINUX_TRANSFER, 0};
    ready_call(&invalid);
    if (invalid.status >= 0) return 41;
    invalid = (struct ReadyLinuxMessage){sizeof(invalid), UINT32_MAX, 0};
    ready_call(&invalid);
    if (invalid.status >= 0) return 42;
    struct ReadyLinuxMessage fill = {sizeof(fill), READY_LINUX_TRANSFER, -1, 0x52445931};
    ready_call(&fill);
    if (fill.status || fill.value != 0x52445931) return 43;
    return 0;
}

#ifdef _WIN32
#include <windows.h>
int main(void)
{
    HMODULE loader = LoadLibraryW(L"vulkan-1.dll");
    if (!loader) return 44;
    typedef int32_t (WINAPI *Version)(uint32_t *);
    Version version = (Version)GetProcAddress(loader, "vkEnumerateInstanceVersion");
    uint32_t reported = 0;
    if (!version || version(&reported) || !reported) return 45;
    FreeLibrary(loader);
    int status = query();
    if (status) return status;
    printf("READY_WIN64_TRANSFER loader=%u\n", reported);
    return 37;
}
#else
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

static void *worker(void *unused)
{
    (void)unused;
    return (void *)(uintptr_t)query();
}

int main(void)
{
    pthread_t workers[4];
    for (int i = 0; i < 4; ++i)
        if (pthread_create(workers + i, NULL, worker, NULL)) return 46;
    for (int i = 0; i < 4; ++i) {
        void *result;
        if (pthread_join(workers[i], &result) || result) return 47;
    }
    pid_t pid = fork();
    if (pid == 0) {
        // A forked guest has no authority to call the parent's graphics queue.
        struct ReadyLinuxMessage denied = {sizeof(denied), READY_LINUX_TRANSFER, 0};
        ready_call(&denied);
        if (denied.status >= 0) _exit(48);
        execl("/bin/true", "true", NULL);
        _exit(49);
    }
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status) return 50;
    return 38;
}
#endif
