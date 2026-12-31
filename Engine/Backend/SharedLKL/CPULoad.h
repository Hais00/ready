/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include <mach/mach.h>
#include <stdio.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>

/* /proc/stat for a client of the shared kernel: how busy the Mac's processors
 * are. Drivers read it to hold back background work, NVIDIA's shader compiler
 * among them, and run it flat out when the file is missing. The counters are
 * the Mac's own, in the 1/100 s ticks both systems use. Waiting for a disk,
 * interrupts and guests are not counted by macOS and stay 0. */
static size_t rk_cpu_load_text(char *text, size_t size)
{
    natural_t count = 0;
    processor_info_array_t info = NULL;
    mach_msg_type_number_t words = 0;
    const mach_port_t host = mach_host_self();
    const kern_return_t kr = host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &count, &info, &words);
    (void)mach_port_deallocate(mach_task_self(), host);
    if (kr) return 0;
    const processor_cpu_load_info_t load = (processor_cpu_load_info_t)info;
    unsigned long long sum[CPU_STATE_MAX] = {0};
    for (natural_t i = 0; i < count; ++i)
        for (int state = 0; state < CPU_STATE_MAX; ++state) sum[state] += load[i].cpu_ticks[state];
    size_t at = (size_t)snprintf(text, size, "cpu  %llu %llu %llu %llu 0 0 0 0 0 0\n", sum[CPU_STATE_USER],
                                 sum[CPU_STATE_NICE], sum[CPU_STATE_SYSTEM], sum[CPU_STATE_IDLE]);
    for (natural_t i = 0; i < count && at < size; ++i)
        at += (size_t)snprintf(text + at, size - at, "cpu%u %u %u %u %u 0 0 0 0 0 0\n", i, load[i].cpu_ticks[CPU_STATE_USER],
                               load[i].cpu_ticks[CPU_STATE_NICE], load[i].cpu_ticks[CPU_STATE_SYSTEM],
                               load[i].cpu_ticks[CPU_STATE_IDLE]);
    (void)vm_deallocate(mach_task_self(), (vm_address_t)info, words * sizeof(*info));
    struct timeval boot = {0};
    size_t length = sizeof(boot);
    if (at < size && !sysctlbyname("kern.boottime", &boot, &length, NULL, 0))
        at += (size_t)snprintf(text + at, size - at, "btime %lld\n", (long long)boot.tv_sec);
    return at < size ? at : 0;
}

/* A host descriptor that reads the counters of this moment once, or -1. */
static int rk_cpu_load_open(void)
{
    char text[8192]; /* below what a pipe takes without a reader */
    const size_t length = rk_cpu_load_text(text, sizeof(text));
    int ends[2];
    if (!length || pipe(ends)) return -1;
    const ssize_t wrote = write(ends[1], text, length);
    (void)close(ends[1]);
    if (wrote == (ssize_t)length) return ends[0];
    (void)close(ends[0]);
    return -1;
}
