// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyNvidiaHost.h"

#include <errno.h>
#include <libproc.h>
#include <mach/arm/thread_status.h>
#include <mach/mach.h>
#include <os/arch/arm64.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/proc_info.h>
#include <sysexits.h>
#include <time.h>
#include <unistd.h>

#ifndef READY_NVIDIA_LEGACY_X18_PROBE
#define READY_NVIDIA_LEGACY_X18_PROBE 0
#endif

extern uint64_t ready_nvidia_probe_x18(uint64_t iterations, uint64_t sentinel, atomic_uint *in_guest,
                                      atomic_uint *finished, bool restore_x18_on_return);
extern const char ready_nvidia_x18_wait_start[], ready_nvidia_x18_wait_end[];

_Static_assert(sizeof(atomic_uint) == sizeof(uint32_t), "The guest probe uses 32-bit acquire and release instructions");

typedef struct {
    thread_t target;
    atomic_uint in_guest;
    atomic_uint finished;
    ReadyNvidiaHostReport *report;
} ReadyNvidiaHostSuspension;

static void *suspend_guest(void *context)
{
    ReadyNvidiaHostSuspension *test = context;
    ReadyNvidiaHostReport *report = test->report;
    const struct timespec delay = { .tv_nsec = 1000000 };
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        if (atomic_load_explicit(&test->finished, memory_order_acquire)) return NULL;
        if (atomic_load_explicit(&test->in_guest, memory_order_acquire)) break;
        nanosleep(&delay, NULL);
    }
    if (!atomic_load_explicit(&test->in_guest, memory_order_acquire)) return NULL;

    report->suspend_status = thread_suspend(test->target);
    if (report->suspend_status == KERN_SUCCESS) {
        arm_thread_state64_t frame;
        mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
        report->inspect_status = thread_get_state(test->target, ARM_THREAD_STATE64, (thread_state_t)&frame, &count);
        if (report->inspect_status == KERN_SUCCESS && count == ARM_THREAD_STATE64_COUNT) {
            const uintptr_t pc = arm_thread_state64_get_pc(frame);
            report->suspended_in_guest = pc >= (uintptr_t)ready_nvidia_x18_wait_start &&
                                         pc < (uintptr_t)ready_nvidia_x18_wait_end;
            report->suspended_x18 = frame.__x[18];
        }
    }
    atomic_store_explicit(&test->finished, 1, memory_order_release);
    if (report->suspend_status == KERN_SUCCESS) {
        report->resume_status = thread_resume(test->target);
        if (report->resume_status != KERN_SUCCESS) {
            fprintf(stderr, "Ready In Process: NVIDIA host diagnostic could not resume its thread (Mach status %d).\n",
                    report->resume_status);
            _exit(EX_UNAVAILABLE);
        }
    }
    return NULL;
}

static int32_t task_context_switches(void)
{
    struct proc_taskinfo task;
    int bytes = proc_pidinfo(getpid(), PROC_PIDTASKINFO, 0, &task, sizeof(task));
    return bytes == (int)sizeof(task) ? task.pti_csw : -1;
}

int ready_nvidia_probe_host(ReadyNvidiaHostReport *report)
{
    if (report == NULL) return EINVAL;
    *report = (ReadyNvidiaHostReport){
        .task_context_switches = -1,
        .suspend_status = KERN_FAILURE,
        .inspect_status = KERN_FAILURE,
        .resume_status = KERN_FAILURE,
    };
    if (__builtin_available(macOS 26.4, *)) {
        const bool legacy = READY_NVIDIA_LEGACY_X18_PROBE != 0;
        report->available = true;
        if (!legacy && os_custom_x18_abi_enabled()) return EBUSY;

        sigset_t all_signals, previous_signals;
        if (sigfillset(&all_signals) != 0) return errno;
        int error = pthread_sigmask(SIG_SETMASK, &all_signals, &previous_signals);
        if (error != 0) return error;

        ReadyNvidiaHostSuspension test = { .target = pthread_mach_thread_np(pthread_self()), .report = report };
        pthread_t sampler;
        error = pthread_create(&sampler, NULL, suspend_guest, &test);
        if (error != 0) {
            pthread_sigmask(SIG_SETMASK, &previous_signals, NULL);
            return error;
        }
        report->expected_x18 = UINT64_C(0x5ca7a1e4b02041d3);
        const int32_t before = task_context_switches();
        if (!legacy) {
            os_set_custom_x18_abi_enabled(true);
            report->entered_custom_mode = os_custom_x18_abi_enabled();
        }
        if (legacy || report->entered_custom_mode) {
            report->observed_x18 = ready_nvidia_probe_x18(UINT64_C(1000000000), report->expected_x18,
                                                         &test.in_guest, &test.finished, legacy);
        }
        if (!legacy) {
            report->remained_in_custom_mode = os_custom_x18_abi_enabled();
            if (report->remained_in_custom_mode) os_set_custom_x18_abi_enabled(false);
        }
        report->restored_native_mode = legacy || !os_custom_x18_abi_enabled();
        if (!report->restored_native_mode) __builtin_trap();

        const int32_t after = task_context_switches();
        if (before >= 0 && after >= before) report->task_context_switches = after - before;
        atomic_store_explicit(&test.finished, 1, memory_order_release);
        const int join_error = pthread_join(sampler, NULL);
        if (join_error != 0) __builtin_trap();
        error = pthread_sigmask(SIG_SETMASK, &previous_signals, NULL);
        if (error != 0) return error;
        if (!report->suspended_in_guest || report->suspended_x18 != report->expected_x18) return EAGAIN;
        return (legacy || (report->entered_custom_mode && report->remained_in_custom_mode)) &&
               report->restored_native_mode &&
               report->expected_x18 == report->observed_x18 ? 0 : EIO;
    }
    return ENOTSUP;
}
