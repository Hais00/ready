// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_NVIDIA_HOST_H
#define READY_NVIDIA_HOST_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool available;
    bool entered_custom_mode;
    bool remained_in_custom_mode;
    bool restored_native_mode;
    bool suspended_in_guest;
    uint64_t expected_x18;
    uint64_t suspended_x18;
    uint64_t observed_x18;
    int32_t task_context_switches;
    int32_t suspend_status;
    int32_t inspect_status;
    int32_t resume_status;
} ReadyNvidiaHostReport;

/* Exercise the native, per-thread ABI transition through a Mach thread
 * suspension without opening a device. For the dedicated Ready diagnostic
 * process only. Call on a Darwin thread in its normal ABI mode. Returns errno. */
int ready_nvidia_probe_host(ReadyNvidiaHostReport *report);

#endif
