// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
// Device-memory access emulation for GPU BAR mappings.
//
// On Apple silicon a PCIe BAR (here: the NVIDIA BAR1 aperture onto VRAM,
// aliased into LKL's user window) is mapped as Device memory, where an
// access not aligned to its own size (or DC ZVA) takes an alignment fault.
// Linux on ARM64 maps the same aperture Normal Non-cacheable, so GPU drivers,
// translators and games write it freely. This module completes such
// accesses: the SIGBUS handler decodes the faulting load/store, performs it
// with aligned pieces, and patches the instruction (when its code may be
// patched) into a branch to a generated trampoline, so later executions do
// not fault: aligned or RAM accesses run the original instruction, unaligned
// device accesses are split. Only alignment faults reach it; anything else
// goes to the next handler unchanged.
#ifndef READY_DEVICE_ACCESS_H
#define READY_DEVICE_ACCESS_H

#include <signal.h>
#include <stdbool.h>
#include <sys/ucontext.h>

/* READY_DEVACCESS=0 disables; READY_DEVACCESS_PATCH=0 keeps the signal path
 * only; READY_DEVACCESS_STATS=1 prints counters every 5 s. */
void ready_device_access_init(void);
/* From a SIGBUS handler. Returns true when the fault was completed. */
bool ready_device_access_fault(siginfo_t *info, ucontext_t *context);
void ready_device_access_report(const char *when);

#endif
