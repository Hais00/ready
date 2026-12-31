// SPDX-License-Identifier: GPL-3.0-only
// CPU-only FEX transition with the same v2 record as the generated ELF stubs.
// Includes guest packing, LKD reads/writes, and the callback, no Vulkan driver.
#include "ReadyLinuxResident.h"
#include <stdint.h>
enum { warmup = 20000, batch = 250000, samples = 7, opcode = 0x54494d45 };
#ifdef __linux__
#include "ReadyResidentThunk.h"
extern void ready_call(struct ReadyLinuxMessage *);
asm(".text\n.globl ready_call\nready_call:\n.byte 0x0f,0x3f\n.byte " READY_RESIDENT_ASM "\n");
int main(void)
{
    for (unsigned i = 0; i <= warmup + batch * samples; ++i) {
        struct ReadyLinuxMessage msg = {.size = sizeof(msg), .operation = READY_LINUX_VULKAN,
                                        .status = -4, .value = opcode, .args = {i, 3, 1, 0, 0}};
        ready_call(&msg);
        if (msg.status || msg.args[0] != i) return 1;
    }
    return 0;
}
#else
#include "ReadyWindowsHost.h"
#include <dlfcn.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
// Emulate the resident backend's host signal handler on a CPU-only fixture.
// Exercise one native cache-register read before the warmup interval.
static volatile sig_atomic_t forwarded;
static void ctr_signal(int sig, siginfo_t *info, void *ctx)
{
    ucontext_t *uc = ctx;
    const uint32_t instruction = *(const uint32_t *)uc->uc_mcontext->__ss.__pc;
    const unsigned rt = instruction & 31;
    if (sig != SIGILL || !info || (instruction & ~31u) != 0xd53b0020u || rt >= 29) _exit(80);
    uc->uc_mcontext->__ss.__x[rt] = 0x8444c004;
    uc->uc_mcontext->__ss.__pc += 4;
    forwarded = 1;
}
struct Timing { uint64_t ticks[samples + 1]; unsigned seen; };
static int32_t callback(void *context, struct ReadyLinuxMessage *m, const struct ReadyLinuxMemory *memory)
{
    struct Timing *t = context;
    unsigned i = t->seen++;
    if (!i) {
        uint64_t value;
        __asm__ volatile ("mrs %0, ctr_el0" : "=r"(value));
        if (!value || (forwarded && value != 0x8444c004)) return -1;
    }
    if (!memory || m->value != opcode || m->args[0] != i || m->args[1] != 3 || m->args[2] != 1) return -1;
    if (i >= warmup && i <= warmup + batch * samples && (i - warmup) % batch == 0)
        t->ticks[(i - warmup) / batch] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    return 0;
}
static int32_t deny(void *context, struct ReadyLinuxMessage *m)
{
    (void)context; (void)m;
    return -1;
}
int main(int argc, const char *argv[])
{
    if (argc != 6 || ready_prepare_windows_host(argv[0], argv) || getpagesize() != 4096) return 1;
    void *host = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!host) return 2;
    ReadyLinuxResidentRun run = (ReadyLinuxResidentRun)dlsym(host, "ready_linux_guest_v2");
    ReadyLinuxResidentReserve release = (ReadyLinuxResidentReserve)dlsym(host, "ready_linux_guest_release_v2");
    if (!run || !release) return 3;
    struct Timing timing = {0};
    const char *args[] = {"/game/measure"};
    const struct ReadyLinuxLaunch call = {sizeof(call), 1, 0, 0, argv[2], argv[3], argv[4],
                                          argv[5], args, NULL, &timing, deny, callback, NULL};
    struct sigaction action = {0}, previous, after;
    action.sa_flags = SA_SIGINFO;
    action.sa_sigaction = ctr_signal;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGILL, &action, &previous)) return 5;
    int status = run(&call);
    if (sigaction(SIGILL, &previous, &after) || after.sa_sigaction != ctr_signal) return 6;
    printf("READY_NATIVE_CTR forwarded=%d restored=1\n", (int)forwarded);
    if (release() || status || timing.seen != warmup + batch * samples + 1) {
        fprintf(stderr, "thunk benchmark status=%d calls=%u\n", status, timing.seen);
        return 4;
    }
    for (unsigned i = 0; i < samples; i++)
        printf("READY_THUNK page=4096 bytes=%zu calls=%d ns=%.3f\n", sizeof(struct ReadyLinuxMessage),
               batch, (double)(timing.ticks[i+1] - timing.ticks[i]) / batch);
    return 0;
}
#endif
